#include "LuaWorldSync.hpp"

#include <chrono>
#include <cmath>
#include <limits>
#include <mutex>
#include <vector>

#include <components/misc/strings/algorithm.hpp>
#include <components/openmw-mp/Base/BaseActor.hpp>
#include <components/openmw-mp/TimedLog.hpp>
#include <components/openmw-mp/Utils.hpp>

#include "../mwbase/dialoguemanager.hpp"
#include "../mwbase/environment.hpp"
#include "../mwbase/journal.hpp"
#include "../mwbase/world.hpp"
#include "../mwmechanics/creaturestats.hpp"
#include "../mwmechanics/npcstats.hpp"
#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/worldmodel.hpp"

#include "ActorList.hpp"
#include "CellController.hpp"
#include "LocalPlayer.hpp"
#include "Main.hpp"
#include "MechanicsHelper.hpp"
#include "Networking.hpp"
#include "ObjectList.hpp"
#include "PlayerList.hpp"
#include "ScriptSync.hpp"
#include "Worldstate.hpp"
#include "LuaSync.hpp" // tes3mp addition: records created by Lua

using namespace mwmp;

namespace
{
    // Placements waiting for the server to give their object an mpNum
    struct PendingPlacement
    {
        ESM::RefNum mRefNum;
        std::string mRefId;
        std::string mCell;
        ESM::Cell mCellData;
        ESM::Position mPosition;
        std::chrono::steady_clock::time_point mTime;
        // Moved again before the server answered: its final location is sent once it has an mpNum
        bool mMoved = false;
    };

    std::mutex sMutex;
    std::vector<std::function<void()>> sPosted;
    std::vector<PendingPlacement> sPending;

    constexpr const char* sOrigin = "lua";

    /// Mark a placement still waiting for the server as moved. False when the object has none.
    bool markPendingMoved(const MWWorld::Ptr& ptr)
    {
        std::lock_guard lock(sMutex);
        for (PendingPlacement& pending : sPending)
        {
            if (pending.mRefNum == ptr.getCellRef().getRefNum())
            {
                pending.mMoved = true;
                return true;
            }
        }
        return false;
    }

    bool inMultiplayerCell(const MWWorld::Ptr& ptr)
    {
        return !ptr.isEmpty() && ptr.isInCell() && !ptr.getCell()->getCell()->isEsm4()
            && ptr.getCell() != &MWBase::Environment::get().getWorldModel()->getDraftCell();
    }

    bool isSynced(const MWWorld::Ptr& ptr)
    {
        return ptr.getCellRef().getMpNum() != 0 || ptr.getCellRef().getRefNum().hasContentFile();
    }

    bool isPlayer(const MWWorld::Ptr& ptr)
    {
        return ptr == MWBase::Environment::get().getWorld()->getPlayerPtr() || PlayerList::isDedicatedPlayer(ptr);
    }

    ObjectList* prepare(const MWWorld::Ptr& ptr)
    {
        ObjectList* objectList = Main::get().getNetworking()->getObjectList();
        objectList->reset();
        objectList->packetOrigin = CLIENT_SCRIPT_GLOBAL;
        objectList->originClientScript = sOrigin;
        if (!ptr.isEmpty() && ptr.isInCell())
            objectList->cell = ptr.getCell()->getCell()->getEsm3();
        return objectList;
    }

    LocalPlayer* localPlayer()
    {
        return Main::get().getLocalPlayer();
    }
}

bool LuaWorldSync::isActive()
{
    return Main::isInitialized() && localPlayer()->isLoggedIn();
}

void LuaWorldSync::post(std::function<void()> fn)
{
    if (!Main::isInitialized())
        return;
    std::lock_guard lock(sMutex);
    sPosted.push_back(std::move(fn));
}

void LuaWorldSync::flush()
{
    std::vector<std::function<void()>> posted;
    {
        std::lock_guard lock(sMutex);
        posted.swap(sPosted);

        // Placements the server never answered, for example because it rejected them
        const auto now = std::chrono::steady_clock::now();
        std::erase_if(sPending, [&](const PendingPlacement& p) {
            if (now - p.mTime <= std::chrono::seconds(30))
                return false;
            LOG_MESSAGE_SIMPLE(TimedLog::LOG_WARN, "The server never confirmed the placement of %s in %s: other "
                "players may not see it", p.mRefId.c_str(), p.mCell.c_str());
            return true;
        });
    }
    for (const auto& fn : posted)
    {
        try
        {
            fn();
        }
        catch (const std::exception& e)
        {
            LOG_MESSAGE_SIMPLE(TimedLog::LOG_WARN, "Failed to send a Lua world change: %s", e.what());
        }
    }
}

void LuaWorldSync::objectEnabled(const MWWorld::Ptr& ptr, bool enabled)
{
    if (!isActive() || !inMultiplayerCell(ptr) || !isSynced(ptr) || isPlayer(ptr))
        return;
    ObjectList* objectList = prepare(ptr);
    objectList->addObjectState(ptr, enabled);
    objectList->sendObjectState();
}

void LuaWorldSync::objectScaled(const MWWorld::Ptr& ptr, float scale)
{
    if (!isActive() || !inMultiplayerCell(ptr) || !isSynced(ptr) || isPlayer(ptr))
        return;
    ObjectList* objectList = prepare(ptr);
    objectList->addObjectScale(ptr, scale);
    objectList->sendObjectScale();
}

void LuaWorldSync::objectRemoved(const MWWorld::Ptr& ptr)
{
    if (!isActive() || !inMultiplayerCell(ptr) || !isSynced(ptr) || isPlayer(ptr))
        return;
    ObjectList* objectList = prepare(ptr);
    objectList->addObjectGeneric(ptr);
    objectList->sendObjectDelete();
}

void LuaWorldSync::objectPlaced(const MWWorld::Ptr& ptr)
{
    if (!isActive() || !inMultiplayerCell(ptr) || isPlayer(ptr))
        return;

    // Placed once only: moves before the server's answer are sent after it, so mods that place an object and then
    // adjust it (snapping to the ground, offsets, rotations) don't create a second one
    if (markPendingMoved(ptr))
        return;

    const std::string refId = ptr.getCellRef().getRefId().serializeText();
    if (LuaSync::isLocalOnlyRecordId(refId))
    {
        // Records created by Lua scripts only exist on the client that created them
        LOG_MESSAGE_SIMPLE(TimedLog::LOG_WARN, "Not sending the placement of %s, a record that only exists on this "
            "client", refId.c_str());
        return;
    }

    {
        std::lock_guard lock(sMutex);
        const ESM::Cell& cell = ptr.getCell()->getCell()->getEsm3();
        sPending.push_back({ ptr.getCellRef().getRefNum(), refId, cell.getShortDescription(), cell,
            ptr.getRefData().getPosition(), std::chrono::steady_clock::now() });
    }

    LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "Placing %s (count %i) in %s for the other players", refId.c_str(),
        ptr.getCellRef().getCount(), ptr.getCell()->getCell()->getEsm3().getShortDescription().c_str());

    ObjectList* objectList = prepare(ptr);
    if (ptr.getClass().isActor())
    {
        objectList->addObjectSpawn(ptr);
        objectList->sendObjectSpawn();
    }
    else
    {
        objectList->addObjectPlace(ptr);
        objectList->sendObjectPlace();
    }
}

LuaWorldSync::Location LuaWorldSync::capture(const MWWorld::Ptr& ptr)
{
    Location location;
    if (!isActive() || ptr.isEmpty())
        return location;
    location.mInWorld = inMultiplayerCell(ptr);
    location.mSynced = location.mInWorld && isSynced(ptr);
    location.mIsActor = ptr.getClass().isActor();
    if (location.mInWorld)
    {
        location.mCell = ptr.getCell()->getCell()->getEsm3();
        location.mObject = Main::get().getNetworking()->getObjectList()->getBaseObjectFromPtr(ptr);
        location.mPosition = ptr.getRefData().getPosition();
    }
    return location;
}

void LuaWorldSync::objectMoved(const Location& from, const MWWorld::Ptr& to)
{
    if (!isActive() || isPlayer(to))
        return;

    if (from.mIsActor)
    {
        // Actors keep their identity: the server moves them to the new cell
        if (!from.mSynced || !inMultiplayerCell(to)
            || CellController::isSameCell(from.mCell, to.getCell()->getCell()->getEsm3()))
        {
            if (!from.mSynced)
                objectPlaced(to);
            return;
        }

        BaseActor baseActor;
        baseActor.refNum = to.getCellRef().getMpRefNumIndex();
        baseActor.mpNum = to.getCellRef().getMpNum();
        baseActor.cell = to.getCell()->getCell()->getEsm3();
        baseActor.position = to.getRefData().getPosition();
        baseActor.isFollowerCellChange = true;

        ActorList* actorList = Main::get().getNetworking()->getActorList();
        actorList->reset();
        actorList->cell = from.mCell;
        actorList->addCellChangeActor(baseActor);
        actorList->sendCellChangeActors();
        return;
    }

    if (!from.mSynced)
    {
        objectPlaced(to);
        return;
    }

    // Placed moments ago: the server's answer has to give it its mpNum first
    if (markPendingMoved(to))
        return;

    // Other objects keep their identity within a cell, and are removed and placed again when they change cells
    if (inMultiplayerCell(to) && CellController::isSameCell(from.mCell, to.getCell()->getCell()->getEsm3()))
    {
        // Mods that keep an object where it should be by teleporting it every frame don't send anything while it
        // stays there
        const ESM::Position& now = to.getRefData().getPosition();
        bool same = true;
        for (int i = 0; i < 3; ++i)
            same = same && now.pos[i] == from.mPosition.pos[i] && now.rot[i] == from.mPosition.rot[i];
        if (!same)
            sendMoveAndRotate(to);
        return;
    }
    {
        ObjectList* objectList = prepare(MWWorld::Ptr());
        objectList->cell = from.mCell;
        objectList->addBaseObject(from.mObject);
        objectList->sendObjectDelete();
    }
    // Its placement in the new cell gives it a new mpNum, which the server's answer must be able to claim
    to.getCellRef().setMpNum(0);
    objectPlaced(to);
}

void LuaWorldSync::sendMoveAndRotate(const MWWorld::Ptr& ptr)
{
    if (!isActive() || !inMultiplayerCell(ptr) || !isSynced(ptr) || isPlayer(ptr))
        return;
    ObjectList* objectList = prepare(ptr);
    objectList->addObjectMove(ptr);
    objectList->sendObjectMove();
    objectList->sendObjectRotate();
}

void LuaWorldSync::containerChanged(const MWWorld::Ptr& container, const MWWorld::Ptr& item, int count, bool added)
{
    // Players' inventories are sent by ContainerStore itself
    if (!isActive() || count <= 0 || !inMultiplayerCell(container) || !isSynced(container) || isPlayer(container))
        return;

    ObjectList* objectList = prepare(container);
    objectList->action = added ? BaseObjectList::ADD : BaseObjectList::REMOVE;
    objectList->containerSubAction = BaseObjectList::NONE;
    BaseObject baseObject = objectList->getBaseObjectFromPtr(container);
    objectList->addContainerItem(baseObject, item, added ? count : 0, added ? 0 : count);
    objectList->addBaseObject(baseObject);
    objectList->sendContainer();
}

LuaWorldSync::ItemData LuaWorldSync::captureItemData(const MWWorld::Ptr& item)
{
    ItemData data;
    if (item.isEmpty())
        return data;
    data.mCharge = item.getCellRef().getCharge();
    data.mEnchantmentCharge = item.getCellRef().getEnchantmentCharge();
    data.mSoul = item.getCellRef().getSoul();
    data.mInContainer = item.getContainerStore() != nullptr;
    return data;
}

void LuaWorldSync::itemDataChanged(const MWWorld::Ptr& item, const ItemData& before)
{
    if (!isActive() || item.isEmpty() || item.getContainerStore() == nullptr)
        return;
    // A new item that was put into this container after the change was sent with its new data. Sending the change as
    // well left a second copy in the container, because the server has none with the old data to remove
    if (!before.mInContainer)
        return;
    const ItemData after = captureItemData(item);
    if (after.mCharge == before.mCharge && after.mEnchantmentCharge == before.mEnchantmentCharge
        && after.mSoul == before.mSoul)
        return;
    const int count = item.getCellRef().getCount();
    if (count <= 0)
        return;

    mwmp::Item removed = MechanicsHelper::getItem(item, count);
    removed.charge = before.mCharge;
    removed.enchantmentCharge = before.mEnchantmentCharge;
    removed.soul = before.mSoul.serializeText();

    const MWWorld::Ptr owner = item.getContainerStore()->getPtr();
    if (owner == MWBase::Environment::get().getWorld()->getPlayerPtr())
    {
        localPlayer()->sendItemChange(MechanicsHelper::getItem(item, count), InventoryChanges::ADD);
        localPlayer()->sendItemChange(removed, InventoryChanges::REMOVE);
        return;
    }
    if (!inMultiplayerCell(owner) || !isSynced(owner) || isPlayer(owner))
        return;

    {
        ObjectList* objectList = prepare(owner);
        objectList->action = BaseObjectList::REMOVE;
        objectList->containerSubAction = BaseObjectList::NONE;
        BaseObject baseObject = objectList->getBaseObjectFromPtr(owner);
        ContainerItem old;
        old.refId = removed.refId;
        old.count = 0;
        old.actionCount = count;
        old.charge = removed.charge;
        old.enchantmentCharge = removed.enchantmentCharge;
        old.soul = removed.soul;
        baseObject.containerItems.push_back(old);
        objectList->addBaseObject(baseObject);
        objectList->sendContainer();
    }
    containerChanged(owner, item, count, true);
}

void LuaWorldSync::lockChanged(const MWWorld::Ptr& ptr, int lockLevel)
{
    if (!isActive() || !inMultiplayerCell(ptr) || !isSynced(ptr))
        return;
    ObjectList* objectList = prepare(ptr);
    objectList->addObjectLock(ptr, lockLevel);
    objectList->sendObjectLock();
}

void LuaWorldSync::trapDisarmed(const MWWorld::Ptr& ptr)
{
    if (!isActive() || !inMultiplayerCell(ptr) || !isSynced(ptr))
        return;
    ObjectList* objectList = prepare(ptr);
    objectList->addObjectTrap(ptr, ptr.getRefData().getPosition(), true);
    objectList->sendObjectTrap();
}

void LuaWorldSync::barterGold(const MWWorld::Ptr& ptr, int gold)
{
    if (!isActive() || !inMultiplayerCell(ptr) || !isSynced(ptr) || isPlayer(ptr))
        return;
    MechanicsHelper::sendGoldPool(ptr, gold);
}

void LuaWorldSync::playerSpell(const MWWorld::Ptr& actor, const ESM::RefId& spellId, bool added)
{
    if (!isActive() || actor != MWBase::Environment::get().getWorld()->getPlayerPtr())
        return;
    localPlayer()->sendSpellChange(spellId.serializeText(), added ? SpellbookChanges::ADD : SpellbookChanges::REMOVE);
}

void LuaWorldSync::playerFaction(const ESM::RefId& factionId)
{
    if (!isActive() || factionId.empty())
        return;
    const MWWorld::Ptr player = MWBase::Environment::get().getWorld()->getPlayerPtr();
    const MWMechanics::NpcStats& stats = player.getClass().getNpcStats(player);
    const std::string id = factionId.serializeText();

    const auto& ranks = stats.getFactionRanks();
    if (auto it = ranks.find(factionId); it != ranks.end())
        localPlayer()->sendFactionRank(id, it->second);
    localPlayer()->sendFactionReputation(id, stats.getFactionReputation(factionId));
    localPlayer()->sendFactionExpulsionState(id, stats.getExpelled(factionId));
}

void LuaWorldSync::playerJournalEntry(const ESM::RefId& questId, int index, const MWWorld::Ptr& actor)
{
    if (isActive())
        localPlayer()->sendJournalEntry(questId.serializeText(), index, actor);
}

void LuaWorldSync::playerJournalIndex(const ESM::RefId& questId, int index)
{
    if (isActive())
        localPlayer()->sendJournalIndex(questId.serializeText(), index);
}

void LuaWorldSync::playerTopic(const ESM::RefId& topicId)
{
    if (isActive())
        localPlayer()->sendTopic(topicId.serializeText());
}

void LuaWorldSync::globalVariable(std::string_view globalId)
{
    if (!isActive())
        return;

    const MWBase::World* world = MWBase::Environment::get().getWorld();
    const char type = world->getGlobalVariableType(globalId);
    const VARIABLE_TYPE variableType = type == 'f' ? FLOAT : type == 'l' ? LONG : SHORT;
    if (type != 'f' && type != 'l' && type != 's')
        return;
    const double value = type == 'f' ? world->getGlobalFloat(globalId) : world->getGlobalInt(globalId);
    ScriptSync::get().globalChanging(globalId, variableType, std::numeric_limits<double>::quiet_NaN(), value,
        CLIENT_GAMEPLAY, ESM::RefId(), false);
}

MWWorld::Ptr LuaWorldSync::claimPlacement(
    const std::string& refId, const MWWorld::CellStore* cellStore, const ESM::Position& position, bool* gone)
{
    if (gone)
        *gone = false;
    if (cellStore == nullptr || cellStore->getCell()->isEsm4())
        return {};
    const std::string cell = cellStore->getCell()->getEsm3().getShortDescription();

    std::lock_guard lock(sMutex);
    for (auto it = sPending.begin(); it != sPending.end(); ++it)
    {
        if (!Misc::StringUtils::ciEqual(it->mRefId, refId) || !Misc::StringUtils::ciEqual(it->mCell, cell)
            || (it->mPosition.asVec3() - position.asVec3()).length() > 1.f)
            continue;

        const PendingPlacement pending = *it;
        const MWWorld::Ptr ptr = MWBase::Environment::get().getWorldModel()->getPtr(pending.mRefNum);
        sPending.erase(it);
        if (ptr.isEmpty() || ptr.mRef->isDeleted() || !ptr.isInCell())
        {
            // Picked up (QuickLoot's theft path takes an item the frame after placing it) or removed before the
            // server answered: the server and the other players have it, this client doesn't
            if (gone)
                *gone = true;
            return {};
        }
        if (ptr.getCellRef().getMpNum() != 0)
            return {};

        // Changes that scripts made before the object had its mpNum are sent once it has one
        sPosted.push_back([pending] {
            const MWWorld::Ptr placed = MWBase::Environment::get().getWorldModel()->getPtr(pending.mRefNum);
            if (placed.isEmpty() || placed.getCellRef().getMpNum() == 0)
                return;
            if (pending.mMoved && inMultiplayerCell(placed))
            {
                // Where the server placed it, and where scripts moved it since
                Location from;
                from.mSynced = true;
                from.mInWorld = true;
                from.mCell = pending.mCellData;
                from.mObject = Main::get().getNetworking()->getObjectList()->getBaseObjectFromPtr(placed);
                from.mObject.position = pending.mPosition;
                const ESM::Position& now = placed.getRefData().getPosition();
                if (!CellController::isSameCell(from.mCell, placed.getCell()->getCell()->getEsm3())
                    || now.asVec3() != pending.mPosition.asVec3()
                    || now.asRotationVec3() != pending.mPosition.asRotationVec3())
                    objectMoved(from, placed);
            }
            if (placed.getCellRef().getScale() != 1.f)
                objectScaled(placed, placed.getCellRef().getScale());
            if (placed.getCellRef().getLockLevel() > 0)
                lockChanged(placed, placed.getCellRef().getLockLevel());
            if (!placed.getRefData().isEnabled())
                objectEnabled(placed, false);
        });
        return ptr;
    }
    return {};
}
