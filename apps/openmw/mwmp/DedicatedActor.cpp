#include <algorithm>
#include "../mwmechanics/aisetting.hpp"
#include <components/settings/values.hpp>
#include <components/misc/resourcehelpers.hpp>
#include <components/openmw-mp/TimedLog.hpp>
#include <components/openmw-mp/Utils.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/mechanicsmanager.hpp"
#include "../mwbase/soundmanager.hpp"
#include "../mwbase/windowmanager.hpp"

#include "../mwdialogue/dialoguemanagerimp.hpp"

#include "../mwmechanics/aiactivate.hpp"
#include "../mwmechanics/aicombat.hpp"
#include "../mwmechanics/aiescort.hpp"
#include "../mwmechanics/aifollow.hpp"
#include "../mwmechanics/aitravel.hpp"
#include "../mwmechanics/aiwander.hpp"

#include "../mwmechanics/creaturestats.hpp"
#include "../mwmechanics/mechanicsmanagerimp.hpp"
#include "../mwmechanics/movement.hpp"

#include "../mwrender/animation.hpp"

#include "../mwworld/action.hpp"
#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/inventorystore.hpp"
#include "../mwworld/worldimp.hpp"

#include "DedicatedActor.hpp"
#include "Main.hpp"
#include "CellController.hpp"
#include "MechanicsHelper.hpp"

using namespace mwmp;

DedicatedActor::DedicatedActor()
{
    drawState = static_cast<char>(MWMechanics::DrawState::Nothing);
    movementFlags = 0;
    animation.groupname = "";
    sound = "";

    hasPositionData = false;
    hasStatsDynamicData = false;
    hasReceivedInitialEquipment = false;
    hasChangedCell = true;

    attack.pressed = false;
    cast.pressed = false;
}

DedicatedActor::~DedicatedActor()
{

}

void DedicatedActor::update(float dt)
{
    // Only move and set anim flags if the framerate isn't too low
    if (dt < 0.1)
    {
        move(dt);
        setAnimFlags();
    }

    setStatsDynamic();
}

void DedicatedActor::setCell(MWWorld::CellStore *cellStore)
{
    MWBase::World *world = MWBase::Environment::get().getWorld();

    ptr = world->moveObject(ptr, cellStore, osg::Vec3f(position.pos[0], position.pos[1], position.pos[2]));
    setMovementSettings();

    hasChangedCell = true;
}

void DedicatedActor::move(float dt)
{
    ESM::Position refPos = ptr.getRefData().getPosition();
    MWBase::World *world = MWBase::Environment::get().getWorld();
    const int maxInterpolationDistance = 40;

    // Apply interpolation only if the position hasn't changed too much from last time
    bool shouldInterpolate = abs(position.pos[0] - refPos.pos[0]) < maxInterpolationDistance && abs(position.pos[1] - refPos.pos[1]) < maxInterpolationDistance && abs(position.pos[2] - refPos.pos[2]) < maxInterpolationDistance;

    // Don't apply linear interpolation if the DedicatedActor has just gone through a cell change, because
    // the interpolated position will be invalid, causing a slight hopping glitch
    if (shouldInterpolate && !hasChangedCell)
    {
        static const int timeMultiplier = 15;
        osg::Vec3f lerp = MechanicsHelper::getLinearInterpolation(refPos.asVec3(), position.asVec3(), dt * timeMultiplier);
        refPos.pos[0] = lerp.x();
        refPos.pos[1] = lerp.y();
        refPos.pos[2] = lerp.z();

        world->moveObject(ptr, osg::Vec3f(refPos.pos[0], refPos.pos[1], refPos.pos[2]));
    }
    else
    {
        setPosition();
        hasChangedCell = false;
    }

    setMovementSettings();
    world->rotateObject(ptr, osg::Vec3f(position.rot[0], position.rot[1], position.rot[2]));
}

void DedicatedActor::setMovementSettings()
{
    MWMechanics::Movement *move = &ptr.getClass().getMovementSettings(ptr);
    move->mPosition[0] = direction.pos[0];
    move->mPosition[1] = direction.pos[1];
    move->mPosition[2] = direction.pos[2];

    // Make sure the values are valid, or we'll get an infinite error loop
    if (!isnan(direction.rot[0]) && !isnan(direction.rot[1]) && !isnan(direction.rot[2]))
    {
        move->mRotation[0] = direction.rot[0];
        move->mRotation[1] = direction.rot[1];
        move->mRotation[2] = direction.rot[2];
    }
}

void DedicatedActor::setPosition()
{
    MWBase::World *world = MWBase::Environment::get().getWorld();
    world->moveObject(ptr, osg::Vec3f(position.pos[0], position.pos[1], position.pos[2]));
}

void DedicatedActor::setAnimFlags()
{
    using namespace MWMechanics;

    MWMechanics::CreatureStats *ptrCreatureStats = &ptr.getClass().getCreatureStats(ptr);

    ptrCreatureStats->setDrawState(static_cast<MWMechanics::DrawState>(drawState));

    ptrCreatureStats->setMovementFlag(CreatureStats::Flag_Run, (movementFlags & CreatureStats::Flag_Run) != 0);
    ptrCreatureStats->setMovementFlag(CreatureStats::Flag_Sneak, (movementFlags & CreatureStats::Flag_Sneak) != 0);
    ptrCreatureStats->setMovementFlag(CreatureStats::Flag_ForceJump, (movementFlags & CreatureStats::Flag_ForceJump) != 0);
    ptrCreatureStats->setMovementFlag(CreatureStats::Flag_ForceMoveJump, (movementFlags & CreatureStats::Flag_ForceMoveJump) != 0);
}

void DedicatedActor::setStatsDynamic()
{
    // Only set dynamic stats if we have received at least one packet about them
    if (!hasStatsDynamicData) return;

    MWMechanics::CreatureStats *ptrCreatureStats = &ptr.getClass().getCreatureStats(ptr);
    MWMechanics::DynamicStat<float> value;

    // Resurrect this Actor if it's not supposed to be dead according to its authority
    if (creatureStats.mDynamic[0].mCurrent > 0)
        MWBase::Environment::get().getMechanicsManager()->resurrect(ptr);

    for (int i = 0; i < 3; ++i)
    {
        value.readState(creatureStats.mDynamic[i]);
        ptrCreatureStats->setDynamic(i, value);
    }
}

void DedicatedActor::setEquipment(bool silent)
{
    if (!ptr.getClass().hasInventoryStore(ptr))
        return;

    MWWorld::InventoryStore& invStore = ptr.getClass().getInventoryStore(ptr);
    const bool isDead = ptr.getClass().getCreatureStats(ptr).isDead();

    // Take off everything that isn't worn anymore first, so that it can be used for another slot
    for (int slot = 0; slot < MWWorld::InventoryStore::Slots; ++slot)
    {
        // If we've somehow received a corrupted item with a count lower than 0, ignore it
        if (equipmentItems[slot].count < 0)
            continue;

        const MWWorld::ContainerStoreIterator it = invStore.getSlot(slot);
        if (it != invStore.end() && !Utils::refIdEquals(it->getCellRef().getRefId(), equipmentItems[slot].refId))
            invStore.unequipSlot(slot);
    }

    for (int slot = 0; slot < MWWorld::InventoryStore::Slots; ++slot)
    {
        const int count = equipmentItems[slot].count;
        const std::string& packetRefId = equipmentItems[slot].refId;
        const int packetCharge = equipmentItems[slot].charge;

        if (count < 0 || packetRefId.empty() || invStore.getSlot(slot) != invStore.end())
            continue;

        MWWorld::ContainerStoreIterator item = findItem(packetRefId, packetCharge);

        if (item == invStore.end())
        {
            // A corpse's items are container contents. The authority's equipment can be older than what was looted
            // here: adding the item back let players loot it again
            if (isDead)
            {
                LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "Not giving %s back to the dead actor %s: it was looted",
                    packetRefId.c_str(), ptr.getCellRef().getRefId().serializeText().c_str());
                continue;
            }

            // A record another client's Lua created that hasn't reached this client
            if (MWBase::Environment::get().getWorld()->getStore().find(Utils::toRefId(packetRefId)) == 0)
            {
                LOG_MESSAGE_SIMPLE(TimedLog::LOG_WARN, "%s wears %s, which has no record here",
                    ptr.getCellRef().getRefId().serializeText().c_str(), packetRefId.c_str());
                continue;
            }

            item = ptr.getClass().getContainerStore(ptr).add(Utils::toRefId(packetRefId), std::max(count, 1), false);
        }

        // Equip items silently if this is the first time equipment is being set for this character
        equipItem(slot, item, packetCharge, silent || !hasReceivedInitialEquipment);
    }

    hasReceivedInitialEquipment = true;
}

void DedicatedActor::setAi()
{
    if (aiAction == mwmp::BaseActorList::SET_AI_SETTING || aiAction == mwmp::BaseActorList::STOP_COMBAT)
    {
        applyAiPackage(ptr, *this);
        return;
    }
    ptr.getClass().getCreatureStats(ptr).setAiSetting(MWMechanics::AiSetting::Fight, 0);
    applyAiPackage(ptr, *this);
}

/*
    tes3mp change (major): also used by the client that simulates the actor (see Cell::readAi), so AI started by
    another player's script takes effect where the actor actually moves
*/
void DedicatedActor::applyAiPackage(const MWWorld::Ptr& ptr, const BaseActor& actor)
{
    const unsigned int aiAction = actor.aiAction;
    const unsigned int aiDistance = actor.aiDistance;
    const unsigned int aiDuration = actor.aiDuration;
    const bool aiShouldRepeat = actor.aiShouldRepeat;
    const ESM::Position& aiCoordinates = actor.aiCoordinates;
    const bool hasAiTarget = actor.hasAiTarget;
    const mwmp::Target& aiTarget = actor.aiTarget;
    MWMechanics::CreatureStats *ptrCreatureStats = &ptr.getClass().getCreatureStats(ptr);

    LOG_APPEND(TimedLog::LOG_VERBOSE, "- actor cellRef: %s %i-%i",
        ptr.getCellRef().getRefId().serializeText().c_str(), ptr.getCellRef().getMpRefNumIndex(), ptr.getCellRef().getMpNum());

    // tes3mp addition: an AI setting changed by another player's script
    if (aiAction == mwmp::BaseActorList::SET_AI_SETTING)
    {
        if (aiDistance <= static_cast<unsigned int>(MWMechanics::AiSetting::Alarm))
        {
            const auto setting = static_cast<MWMechanics::AiSetting>(aiDistance);
            const int value = static_cast<int>(std::min(aiDuration, 100u));
            ptrCreatureStats->setAiSetting(setting, value);
            ptr.getClass().setBaseAISetting(ptr.getCellRef().getRefId(), setting, value);
        }
        return;
    }

    // tes3mp addition: StopCombat from another player's script
    if (aiAction == mwmp::BaseActorList::STOP_COMBAT)
    {
        MWBase::Environment::get().getMechanicsManager()->stopCombat(ptr);
        return;
    }

    if (aiAction == mwmp::BaseActorList::CANCEL)
    {
        LOG_APPEND(TimedLog::LOG_VERBOSE, "-- Cancelling AI sequence");

        ptrCreatureStats->getAiSequence().clear();
    }
    else if (aiAction == mwmp::BaseActorList::TRAVEL)
    {
        LOG_APPEND(TimedLog::LOG_VERBOSE, "-- Travelling to %f, %f, %f",
            aiCoordinates.pos[0], aiCoordinates.pos[1], aiCoordinates.pos[2]);

        MWMechanics::AiTravel package(aiCoordinates.pos[0], aiCoordinates.pos[1], aiCoordinates.pos[2], false);
        ptrCreatureStats->getAiSequence().stack(package, ptr, true);
    }
    else if (aiAction == mwmp::BaseActorList::WANDER)
    {
        LOG_APPEND(TimedLog::LOG_VERBOSE, "-- Wandering for distance %i and duration %i, repetition is %s",
            aiDistance, aiDuration, aiShouldRepeat ? "true" : "false");

        std::vector<unsigned char> idleList;

        MWMechanics::AiWander package(aiDistance, aiDuration, -1, idleList, aiShouldRepeat);
        ptrCreatureStats->getAiSequence().stack(package, ptr, true);
    }
    else if (hasAiTarget)
    {
        MWWorld::Ptr targetPtr;

        if (aiTarget.isPlayer)
        {
            targetPtr = MechanicsHelper::getPlayerPtr(aiTarget);

            LOG_APPEND(TimedLog::LOG_VERBOSE, "-- Has player target %s",
                std::string(targetPtr.getClass().getName(targetPtr)).c_str());
        }
        else
        {
            if (mwmp::Main::get().getCellController()->isLocalActor(aiTarget.refNum, aiTarget.mpNum))
                targetPtr = mwmp::Main::get().getCellController()->getLocalActor(aiTarget.refNum, aiTarget.mpNum)->getPtr();
            else if (mwmp::Main::get().getCellController()->isDedicatedActor(aiTarget.refNum, aiTarget.mpNum))
                targetPtr = mwmp::Main::get().getCellController()->getDedicatedActor(aiTarget.refNum, aiTarget.mpNum)->getPtr();
            else if (aiAction == mwmp::BaseActorList::ACTIVATE)
                targetPtr = MWBase::Environment::get().getWorld()->searchPtrViaUniqueIndex(aiTarget.refNum, aiTarget.mpNum);

            if (targetPtr)
            {
                LOG_APPEND(TimedLog::LOG_VERBOSE, "-- Has actor target %s %i-%i",
                    targetPtr.getCellRef().getRefId().serializeText().c_str(), aiTarget.refNum, aiTarget.mpNum);
            }
            else
            {
                LOG_APPEND(TimedLog::LOG_VERBOSE, "-- Has invalid actor target %i-%i",
                    aiTarget.refNum, aiTarget.mpNum);
            }

        }

        if (targetPtr)
        {
            if (aiAction == mwmp::BaseActorList::ACTIVATE)
            {
                LOG_APPEND(TimedLog::LOG_VERBOSE, "-- Activating target");

                MWMechanics::AiActivate package(targetPtr.getCellRef().getRefId(), false);
                ptrCreatureStats->getAiSequence().stack(package, ptr, true);
            }

            if (aiAction == mwmp::BaseActorList::COMBAT)
            {
                LOG_APPEND(TimedLog::LOG_VERBOSE, "-- Starting combat with target");

                MWMechanics::AiCombat package(targetPtr);
                ptrCreatureStats->getAiSequence().stack(package, ptr, true);
            }
            else if (aiAction == mwmp::BaseActorList::ESCORT)
            {
                LOG_APPEND(TimedLog::LOG_VERBOSE, "-- Being escorted by target, for duration %i, to coordinates %f, %f, %f",
                    aiDuration, aiCoordinates.pos[0], aiCoordinates.pos[1], aiCoordinates.pos[2]);

                MWMechanics::AiEscort package(targetPtr.getCellRef().getRefNum(), "", aiDuration,
                    aiCoordinates.pos[0], aiCoordinates.pos[1], aiCoordinates.pos[2], false);
                ptrCreatureStats->getAiSequence().stack(package, ptr, true);
            }
            else if (aiAction == mwmp::BaseActorList::FOLLOW)
            {
                LOG_APPEND(TimedLog::LOG_VERBOSE, "-- Following target");

                MWMechanics::AiFollow package(targetPtr);
                package.allowAnyDistance(true);
                ptrCreatureStats->getAiSequence().stack(package, ptr, true);
            }
        }
    }
}

void DedicatedActor::playAnimation()
{
    if (!animation.groupname.empty())
    {
        MWBase::Environment::get().getMechanicsManager()->playAnimationGroup(ptr,
            animation.groupname, animation.mode, animation.count, animation.persist);

        animation.groupname.clear();
    }
}

void DedicatedActor::playSound()
{
    if (!sound.empty())
    {
        MWBase::Environment::get().getSoundManager()->say(ptr, Misc::ResourceHelpers::correctSoundPath(VFS::Path::Normalized(sound)));

        MWBase::WindowManager *winMgr = MWBase::Environment::get().getWindowManager();
        if (Settings::gui().mSubtitles)
            winMgr->messageBox(MWBase::Environment::get().getDialogueManager()->getVoiceCaption(sound), MWGui::ShowInDialogueMode_Never);

        sound.clear();
    }
}

/*
    tes3mp change (major): the same item with another condition will do. Armor wears down in fights on the client that
    simulates the actor, and that isn't part of the contents sent here: looking only for an item in the same condition
    found nothing, so the actor stayed naked and got another copy of the item each time
*/
MWWorld::ContainerStoreIterator DedicatedActor::findItem(const std::string& itemId, int charge)
{
    MWWorld::InventoryStore& invStore = ptr.getClass().getInventoryStore(ptr);
    MWWorld::ContainerStoreIterator similar = invStore.end();

    for (auto it = invStore.begin(); it != invStore.end(); ++it)
    {
        if (!Utils::refIdEquals(it->getCellRef().getRefId(), itemId) || invStore.isEquipped(*it))
            continue;
        if (it->getCellRef().getCharge() == charge)
            return it;
        if (similar == invStore.end())
            similar = it;
    }

    return similar;
}

void DedicatedActor::equipItem(int slot, const MWWorld::ContainerStoreIterator& item, int charge, bool noSound)
{
    MWWorld::InventoryStore& invStore = ptr.getClass().getInventoryStore(ptr);

    const std::vector<int> slots = item->getClass().getEquipmentSlots(*item).first;
    if (std::find(slots.begin(), slots.end(), slot) == slots.end())
        return;

    // The simulating client has decided that the actor can wear this, and where
    invStore.equip(slot, item);

    if (item->getClass().hasItemHealth(*item) && item->getCellRef().getCharge() != charge)
        item->getCellRef().setCharge(charge);

    if (!noSound)
        MWBase::Environment::get().getSoundManager()->playSound3D(
            ptr, item->getClass().getUpSoundId(*item), 1.0f, 1.0f);
}

void DedicatedActor::addSpellsActive()
{
    MWMechanics::ActiveSpells& activeSpells = getPtr().getClass().getCreatureStats(getPtr()).getActiveSpells();

    for (const auto& activeSpell : spellsActiveChanges.activeSpells)
    {
        const ESM::RefNum casterActorId = MechanicsHelper::getActorId(activeSpell.caster);

        MechanicsHelper::createSpellGfx(getPtr(), activeSpell.params.mEffects);

        // Don't do a check for a spell's existence, because active effects from potions need to be applied here too
        activeSpells.addMultiplayerSpell(Utils::toRefId(activeSpell.id), activeSpell.isStackingSpell, activeSpell.params.mEffects, activeSpell.params.mDisplayName, casterActorId);
    }
}

void DedicatedActor::removeSpellsActive()
{
    MWMechanics::ActiveSpells& activeSpells = getPtr().getClass().getCreatureStats(getPtr()).getActiveSpells();

    for (const auto& activeSpell : spellsActiveChanges.activeSpells)
    {
        // Remove stacking spells based on their timestamps
        if (activeSpell.isStackingSpell)
        {
            activeSpells.removeMultiplayerSpell(getPtr(), Utils::toRefId(activeSpell.id));
        }
        else
        {
            activeSpells.removeEffectsBySourceSpellId(getPtr(), Utils::toRefId(activeSpell.id));
        }
    }
}

void DedicatedActor::setSpellsActive()
{
    MWMechanics::ActiveSpells& activeSpells = getPtr().getClass().getCreatureStats(getPtr()).getActiveSpells();
    activeSpells.clear(getPtr());

    // Proceed by adding spells active
    addSpellsActive();
}

MWWorld::Ptr DedicatedActor::getPtr()
{
    return ptr;
}

void DedicatedActor::setPtr(const MWWorld::Ptr& newPtr)
{
    ptr = newPtr;

    refId = ptr.getCellRef().getRefId().serializeText();
    refNum = ptr.getCellRef().getMpRefNumIndex();
    mpNum = ptr.getCellRef().getMpNum();

    position = ptr.getRefData().getPosition();
    drawState = static_cast<char>(ptr.getClass().getCreatureStats(ptr).getDrawState());
}

void DedicatedActor::reloadPtr()
{
    MWBase::World* world = MWBase::Environment::get().getWorld();
    world->disable(ptr);
    world->enable(ptr);
}
