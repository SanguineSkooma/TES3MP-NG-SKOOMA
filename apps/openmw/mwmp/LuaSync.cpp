#include "LuaSync.hpp"
#include "ScriptSync.hpp"
#include "NpcMemory.hpp"

#include <yaml-cpp/yaml.h>

#include <components/misc/strings/algorithm.hpp>
#include <components/misc/strings/lower.hpp>
#include <components/openmw-mp/Lua/LuaData.hpp>
#include <components/openmw-mp/TimedLog.hpp>

#include <algorithm>
#include <chrono>
#include <sstream>

#include <components/esm3/esmreader.hpp>

#include "../mwbase/environment.hpp"
#include "../mwworld/esmstore.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwbase/world.hpp"
#include "../mwlua/luamanagerimp.hpp"
#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/worldmodel.hpp"

#include "CellController.hpp"
#include "DedicatedPlayer.hpp"
#include "LocalPlayer.hpp"
#include "LuaWorldSync.hpp"
#include "CrimeSync.hpp"
#include "SpellSync.hpp"
#include "Main.hpp"
#include "Networking.hpp"
#include "PlayerList.hpp"
#include "Worldstate.hpp"

using namespace mwmp;

namespace
{
    // The authority sends the state of authority mode scripts to the server this often, so a new authority loses little after a crash
    constexpr float sStateSaveInterval = 30.f;
    // Player and local script states are sent this often, when they changed
    constexpr float sPlayerStateInterval = 30.f;
    constexpr float sLocalStateInterval = 60.f;

    MWLua::LuaManager* luaManager()
    {
        MWBase::LuaManager* manager = MWBase::Environment::get().getLuaManager();
        return static_cast<MWLua::LuaManager*>(manager);
    }

    bool globMatch(std::string_view pattern, std::string_view text)
    {
        // '*' matches any sequence of characters; comparison is case-insensitive like VFS paths
        size_t p = 0, t = 0, star = std::string_view::npos, mark = 0;
        while (t < text.size())
        {
            if (p < pattern.size() && pattern[p] == '*')
            {
                star = p++;
                mark = t;
            }
            else if (p < pattern.size() && Misc::StringUtils::toLower(pattern[p]) == Misc::StringUtils::toLower(text[t]))
            {
                ++p;
                ++t;
            }
            else if (star != std::string_view::npos)
            {
                p = star + 1;
                t = ++mark;
            }
            else
                return false;
        }
        while (p < pattern.size() && pattern[p] == '*')
            ++p;
        return p == pattern.size();
    }

    LuaSync::Mode parseMode(const std::string& mode)
    {
        return Misc::StringUtils::ciEqual(mode, "authority") ? LuaSync::Mode::Authority : LuaSync::Mode::Client;
    }

    uint64_t localGuid()
    {
        return Main::get().getLocalPlayer()->guid.g;
    }
}

LuaSync& LuaSync::get()
{
    static LuaSync instance;
    return instance;
}

bool LuaSync::isEnabled()
{
    return Main::isInitialized();
}

void LuaSync::clear()
{
    NpcMemory::clear();
    mHasConfig = false;
    mIsAuthority = false;
    mStartedGlobalScripts = false;
    mStartFrames = 0;
    mPatterns.clear();
    mAuthorityPatterns.clear();
    mServerEventPatterns.clear();
    mHasAuthorityEvents = false;
    mAuthorityEvents.clear();
    mSentAuthorityEvents.clear();
    mAuthorityEventsTimer = 0.f;
    {
        std::lock_guard lock(mMutex);
        mIncoming.clear();
        mOutgoing.clear();
    }
    mPendingAuthorityState.clear();
    mHasPendingAuthorityState = false;
    mPlayerStateReceived = false;
    mLastPlayerState.clear();
    mLastLocalStates.clear();
}

LuaSync::Mode LuaSync::getGlobalScriptMode(std::string_view scriptPath) const
{
    // OpenMW's own scripts implement engine behavior for the local player and always run on every client
    if (Misc::StringUtils::ciStartsWith(scriptPath, "scripts/omw/"))
        return Mode::Client;

    for (const auto& [pattern, mode] : mPatterns)
    {
        if (globMatch(pattern, scriptPath))
            return mode;
    }
    return mDefaultMode;
}

void LuaSync::applyConfig(const std::string& policyJson)
{
    mPatterns.clear();
    mAuthorityPatterns.clear();
    mServerEventPatterns.clear();
    mDefaultMode = Mode::Client;

    try
    {
        // JSON is a subset of YAML
        const YAML::Node root = YAML::Load(policyJson);
        if (root["default"])
            mDefaultMode = parseMode(root["default"].as<std::string>());
        if (root["scripts"] && root["scripts"].IsMap())
        {
            for (const auto& entry : root["scripts"])
            {
                const std::string pattern = Misc::StringUtils::lowerCase(entry.first.as<std::string>());
                const Mode mode = parseMode(entry.second.as<std::string>());
                mPatterns.emplace_back(pattern, mode);
                if (mode == Mode::Authority)
                    mAuthorityPatterns.push_back(pattern);
            }
        }
        // Global events the server's scripts want to see (OnLuaGlobalEvent), as names or patterns with *
        if (root["serverEvents"] && root["serverEvents"].IsSequence())
        {
            for (const auto& entry : root["serverEvents"])
                mServerEventPatterns.push_back(entry.as<std::string>());
        }
    }
    catch (const std::exception& e)
    {
        LOG_MESSAGE_SIMPLE(TimedLog::LOG_ERROR, "Invalid Lua script policy from server: %s", e.what());
    }

    if (mDefaultMode == Mode::Authority)
        mAuthorityPatterns.push_back("*");

    mHasConfig = true;
    LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "Lua script policy: default mode %s, %zu script rules",
        mDefaultMode == Mode::Authority ? "authority" : "client", mPatterns.size());
}

bool LuaSync::isLocallySimulated(const MWWorld::Ptr& ptr)
{
    if (!isEnabled() || ptr.isEmpty())
        return true;

    if (ptr == MWBase::Environment::get().getWorld()->getPlayerPtr())
        return true;

    if (PlayerList::isDedicatedPlayer(ptr))
        return false;

    CellController* cellController = Main::get().getCellController();
    if (cellController->isLocalActor(ptr))
        return true;
    if (cellController->isDedicatedActor(ptr))
        return false;

    // Items in inventories and objects that aren't in a cell follow whoever holds them, which is this client
    if (!ptr.isInCell() || ptr.getCell()->getCell()->isEsm4())
        return true;

    return cellController->hasLocalAuthority(ptr.getCell()->getCell()->getEsm3());
}

void LuaSync::noteDrop(const ESM::RefId& refId, bool placed)
{
    if (mPendingDrops.size() > 64) // the server never answered some: forget the oldest
        mPendingDrops.erase(mPendingDrops.begin());
    mPendingDrops.emplace_back(refId, placed);
}

bool LuaSync::takeDrop(const ESM::RefId& refId)
{
    for (auto it = mPendingDrops.begin(); it != mPendingDrops.end(); ++it)
    {
        if (it->first == refId)
        {
            const bool placed = it->second;
            mPendingDrops.erase(it);
            return placed;
        }
    }
    return false;
}

bool LuaSync::hasSimulatingClient(const MWWorld::Ptr& ptr)
{
    if (!isEnabled() || ptr.isEmpty() || isLocallySimulated(ptr))
        return true;
    if (PlayerList::isDedicatedPlayer(ptr))
        return true;
    CellController* cellController = Main::get().getCellController();
    if (cellController->isDedicatedActor(ptr))
        return true;
    return cellController->hasKnownAuthority(ptr.getCell()->getCell()->getEsm3());
}

NetObjectId LuaSync::toNetObject(ESM::RefNum refNum) const
{
    NetObjectId id;
    const MWWorld::Ptr ptr = MWBase::Environment::get().getWorldModel()->getPtr(refNum);

    if (!ptr.isEmpty())
    {
        if (ptr == MWBase::Environment::get().getWorld()->getPlayerPtr())
        {
            id.kind = NetObjectId::PLAYER;
            id.guid = localGuid();
            return id;
        }
        if (DedicatedPlayer* player = PlayerList::isDedicatedPlayer(ptr) ? PlayerList::getPlayer(ptr) : nullptr)
        {
            id.kind = NetObjectId::PLAYER;
            id.guid = player->guid.g;
            return id;
        }
        if (ptr.getCellRef().getMpNum() != 0)
        {
            id.kind = NetObjectId::MP;
            id.mpNum = ptr.getCellRef().getMpNum();
            return id;
        }
    }

    if (refNum.hasContentFile())
    {
        id.kind = NetObjectId::CONTENT;
        id.refNumIndex = refNum.mIndex;
        id.contentFile = refNum.mContentFile;
    }
    return id;
}

ESM::RefNum LuaSync::toLocalObject(const NetObjectId& id) const
{
    switch (id.kind)
    {
        case NetObjectId::CONTENT:
            return ESM::RefNum{ id.refNumIndex, id.contentFile };
        case NetObjectId::MP:
        {
            const MWWorld::Ptr ptr = MWBase::Environment::get().getWorld()->searchPtrViaUniqueIndex(0, id.mpNum);
            return ptr.isEmpty() ? ESM::RefNum() : ptr.getCellRef().getRefNum();
        }
        case NetObjectId::PLAYER:
        {
            if (id.guid == localGuid())
                return MWBase::Environment::get().getWorld()->getPlayerPtr().getCellRef().getRefNum();
            RakNet::RakNetGUID guid;
            guid.g = id.guid;
            DedicatedPlayer* player = PlayerList::getPlayer(guid);
            if (player != nullptr && !player->getPtr().isEmpty())
                return player->getPtr().getCellRef().getRefNum();
            return ESM::RefNum();
        }
        default:
            return ESM::RefNum();
    }
}

std::string LuaSync::dataToNetwork(std::string_view data) const
{
    if (data.empty())
        return {};
    return LuaData::toNetwork(data, [this](LuaData::LocalRefNum r) {
        return toNetObject(ESM::RefNum{ r.index, r.contentFile });
    });
}

std::string LuaSync::dataToLocal(std::string_view data) const
{
    if (data.empty())
        return {};
    return LuaData::toLocal(data, [this](const NetObjectId& id) {
        const ESM::RefNum refNum = toLocalObject(id);
        return LuaData::LocalRefNum{ refNum.mIndex, refNum.mContentFile };
    });
}

void LuaSync::queue(LuaMessage&& message)
{
    std::lock_guard lock(mMutex);
    if (message.data.size() > maxLuaDataSize)
    {
        // Every client computes such data itself (openmw-footsteps fills a 4 MB storage section on each client);
        // a cut copy would only break the others' copy
        if (mOversizedWarned.insert(message.name + '\x1f' + message.key).second)
            LOG_MESSAGE_SIMPLE(TimedLog::LOG_WARN,
                "Not sharing Lua %s (%s): %zu bytes is more than the %u a message can carry; each client keeps its "
                "own", message.name.c_str(), message.key.c_str(), message.data.size(), maxLuaDataSize);
        return;
    }
    mOutgoing.push_back(std::move(message));
}

void LuaSync::sendServerEvent(const std::string& eventName, const std::string& data)
{
    if (!mHasConfig)
        return;
    LuaMessage message;
    message.kind = LuaMessage::GLOBAL_EVENT;
    message.name = eventName;
    message.data = data;
    queue(std::move(message));
}

void LuaSync::onGlobalEvent(const std::string& eventName, const std::string& data)
{
    // Client mode scripts already received the event here; only authority mode scripts and server scripts can
    // be interested in it. Without authority mode scripts, client-only mods create no network traffic at all.
    if (!forwardsGlobalEvent(eventName))
        return;

    LuaMessage message;
    message.kind = LuaMessage::GLOBAL_EVENT;
    message.name = eventName;
    try
    {
        message.data = dataToNetwork(data);
    }
    catch (const std::exception& e)
    {
        LOG_MESSAGE_SIMPLE(TimedLog::LOG_WARN, "Not sending Lua global event %s: %s", eventName.c_str(), e.what());
        return;
    }
    queue(std::move(message));
}

bool LuaSync::forwardsGlobalEvent(std::string_view eventName) const
{
    for (const std::string& pattern : mServerEventPatterns)
    {
        if (globMatch(pattern, eventName))
            return true;
    }
    if (!hasAuthorityModeScripts())
        return false;
    // The authority's own authority mode scripts received it here already
    if (mIsAuthority)
        return false;
    // Until the authority says which events its scripts handle, every event may be one of them
    if (!mHasAuthorityEvents)
        return true;
    return mAuthorityEvents.contains(eventName);
}

void LuaSync::sendAuthorityEvents(float dt)
{
    // Handlers are registered when scripts start; checking now and then also catches scripts added later
    constexpr float interval = 5.f;
    mAuthorityEventsTimer += dt;
    if (mAuthorityEventsTimer < interval)
        return;
    mAuthorityEventsTimer = 0.f;

    std::vector<std::string> names = luaManager()->mpAuthorityHandledEvents();
    std::sort(names.begin(), names.end());
    std::string list;
    for (const std::string& name : names)
    {
        list += name;
        list += '\n';
    }
    if (list == mSentAuthorityEvents)
        return;
    mSentAuthorityEvents = list;

    LuaMessage message;
    message.kind = LuaMessage::AUTHORITY_EVENTS;
    message.data = std::move(list);
    queue(std::move(message));
    LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "Lua authority mode scripts handle %zu global events", names.size());
}

void LuaSync::sendNpcMemory(std::string data)
{
    LuaMessage message;
    message.kind = LuaMessage::PLAYER_NPC_DATA;
    message.data = std::move(data);
    queue(std::move(message));
}

void LuaSync::onRemoteCall(const MWWorld::Ptr& target, const std::string& op, const std::string& data)
{
    LuaMessage message;
    message.kind = LuaMessage::REMOTE_CALL;
    message.name = op;
    message.target = toNetObject(target.getCellRef().getRefNum());
    if (message.target.kind == NetObjectId::NONE)
    {
        LOG_MESSAGE_SIMPLE(TimedLog::LOG_WARN, "Not sending Lua call %s for %s, which only exists on this client",
            op.c_str(), target.getCellRef().getRefId().toDebugString().c_str());
        return;
    }
    if (target.isInCell() && !target.getCell()->getCell()->isEsm4())
        message.cell = target.getCell()->getCell()->getEsm3().getShortDescription();
    try
    {
        message.data = dataToNetwork(data);
    }
    catch (const std::exception& e)
    {
        LOG_MESSAGE_SIMPLE(TimedLog::LOG_WARN, "Not sending Lua call %s: %s", op.c_str(), e.what());
        return;
    }
    queue(std::move(message));
}

void LuaSync::onEffect(const MWWorld::Ptr& target, const std::string& op, const std::string& data)
{
    LuaMessage message;
    message.kind = LuaMessage::EFFECT;
    message.name = op;
    MWWorld::Ptr where = target;
    if (!target.isEmpty())
    {
        message.target = toNetObject(target.getCellRef().getRefNum());
        if (message.target.kind == NetObjectId::NONE)
            return; // only exists on this client
    }
    else
        where = MWBase::Environment::get().getWorld()->getPlayerPtr(); // effects at a position, near the player
    if (!where.isInCell() || where.getCell()->getCell()->isEsm4())
        return;
    message.cell = where.getCell()->getCell()->getEsm3().getShortDescription();
    try
    {
        message.data = dataToNetwork(data);
    }
    catch (const std::exception& e)
    {
        LOG_MESSAGE_SIMPLE(TimedLog::LOG_VERBOSE, "Not sharing Lua effect %s: %s", op.c_str(), e.what());
        return;
    }
    queue(std::move(message));
}

void LuaSync::onOwnerChanged(const MWWorld::Ptr& object, std::string_view property, std::string value)
{
    if (isEnabled())
        get().onItemDataChanged(object, property, value);
}

void LuaSync::onItemDataChanged(const MWWorld::Ptr& item, std::string_view property, const std::string& data)
{
    // Items in inventories and containers follow the inventory and container sync
    if (!mHasConfig || !item.isInCell() || item.getCell()->getCell()->isEsm4())
        return;
    LuaMessage message;
    message.kind = LuaMessage::ITEM_DATA;
    message.name = property;
    message.target = toNetObject(item.getCellRef().getRefNum());
    if (message.target.kind == NetObjectId::NONE)
        return;
    message.cell = item.getCell()->getCell()->getEsm3().getShortDescription();
    message.data = data;
    queue(std::move(message));
}

void LuaSync::onLocalEvent(const MWWorld::Ptr& target, const std::string& eventName, const std::string& data)
{
    // Attacks on objects simulated elsewhere travel as TES3MP attack packets, and the victim's client feeds them
    // into its own Lua combat scripts. Spells travel as cast packets, and the target's client applies their effects
    // when it casts them itself
    if (eventName == "Hit" || eventName == "ApplyMagicEffects")
        return;

    LuaMessage message;
    message.kind = LuaMessage::LOCAL_EVENT;
    message.name = eventName;
    message.target = toNetObject(target.getCellRef().getRefNum());

    if (message.target.kind == NetObjectId::NONE)
    {
        LOG_MESSAGE_SIMPLE(TimedLog::LOG_VERBOSE, "Not sending Lua event %s to %s, which only exists on this client",
            eventName.c_str(), target.getCellRef().getRefId().toDebugString().c_str());
        return;
    }

    if (target.isInCell() && !target.getCell()->getCell()->isEsm4())
        message.cell = target.getCell()->getCell()->getEsm3().getShortDescription();

    try
    {
        message.data = dataToNetwork(data);
    }
    catch (const std::exception& e)
    {
        LOG_MESSAGE_SIMPLE(TimedLog::LOG_WARN, "Not sending Lua event %s: %s", eventName.c_str(), e.what());
        return;
    }
    queue(std::move(message));
}

void LuaSync::onStorageValueChanged(std::string_view section, std::string_view key, std::string data, bool persistent)
{
    // Every client shares its writes, the last one wins; a value this client sent or received already isn't sent
    const std::size_t hash = std::hash<std::string>{}(data);
    auto [entry, inserted] = mStorageHashes.try_emplace(std::string(section) + '\x1f' + std::string(key), hash);
    if (!inserted && entry->second == hash)
        return;
    entry->second = hash;

    LuaMessage message;
    message.kind = LuaMessage::STORAGE_SET;
    message.flags = persistent ? LuaMessage::FLAG_PERSISTENT : LuaMessage::FLAG_NONE;
    message.name = std::string(section);
    message.key = std::string(key);
    message.data = dataToNetwork(data);
    queue(std::move(message));
}

void LuaSync::onStorageSectionReplaced(std::string_view section, std::string data)
{
    const std::string prefix = std::string(section) + '\x1f';
    std::erase_if(mStorageHashes, [&](const auto& entry) { return entry.first.starts_with(prefix); });

    LuaMessage message;
    message.kind = LuaMessage::STORAGE_RESET;
    message.name = std::string(section);
    message.data = dataToNetwork(data);
    queue(std::move(message));
}

void LuaSync::receive(const std::vector<LuaMessage>& messages)
{
    // Records are added right away: objects and items that use them may arrive in the next packets
    std::vector<LuaMessage> queued;
    for (const LuaMessage& message : messages)
    {
        if (message.kind == LuaMessage::RECORD)
            addSharedRecord(message);
        // mwscripts run on this thread, with the packets that set their variables
        else if (message.kind == LuaMessage::SCRIPT_STATE || message.kind == LuaMessage::PLAYER_SCRIPTS)
            ScriptSync::get().receive(message);
        else
            queued.push_back(message);
    }

    std::lock_guard lock(mMutex);
    mIncoming.insert(mIncoming.end(), queued.begin(), queued.end());
}

bool LuaSync::sharesRecords() const
{
    std::lock_guard lock(mRecordMutex);
    return isEnabled() && mHasRecordBlock;
}

std::optional<ESM::RefId> LuaSync::findSharedRecord(const std::string& contentHash) const
{
    std::lock_guard lock(mRecordMutex);
    auto found = mSharedRecordsByContent.find(contentHash);
    if (found == mSharedRecordsByContent.end())
        return std::nullopt;
    return found->second;
}

void LuaSync::onRecordCreated(const ESM::RefId& id, const std::string& contentHash, std::string data)
{
    {
        std::lock_guard lock(mRecordMutex);
        mSharedRecords.insert(id);
        mSharedRecordsByContent.emplace(contentHash, id);
    }
    LuaMessage message;
    message.kind = LuaMessage::RECORD;
    message.name = id.serializeText();
    message.key = contentHash;
    message.data = std::move(data);
    queue(std::move(message));
    mHasOutgoingRecords = true;
}

void LuaSync::flushRecords()
{
    if (!mHasOutgoingRecords.exchange(false))
        return;

    std::vector<LuaMessage> records;
    {
        std::lock_guard lock(mMutex);
        const auto isOther = [](const LuaMessage& message) { return message.kind != LuaMessage::RECORD; };
        const auto first = std::stable_partition(mOutgoing.begin(), mOutgoing.end(), isOther);
        records.assign(std::make_move_iterator(first), std::make_move_iterator(mOutgoing.end()));
        mOutgoing.erase(first, mOutgoing.end());
    }
    if (records.empty())
        return;

    // This can be called while received messages are being handled, which are in the same place
    Worldstate* worldstate = Main::get().getNetworking()->getWorldstate();
    records.swap(worldstate->luaMessages);
    WorldstatePacket* packet = Main::get().getNetworking()->getWorldstatePacket(ID_LUA_MESSAGE);
    packet->setWorldstate(worldstate);
    packet->Send();
    records.swap(worldstate->luaMessages);
}

bool LuaSync::isLocalOnlyRecordId(const ESM::RefId& id)
{
    if (!Utils::isDynamicRefId(id))
        return false;
    LuaSync& sync = get();
    std::lock_guard lock(sync.mRecordMutex);
    return sync.mSharedRecords.count(id) == 0;
}

bool LuaSync::isLocalOnlyRecordId(std::string_view id)
{
    if (!Utils::isDynamicRefId(id))
        return false;
    return isLocalOnlyRecordId(ESM::RefId::deserializeText(id));
}

void LuaSync::addSharedRecord(const LuaMessage& message)
{
    MWWorld::ESMStore& store = *MWBase::Environment::get().getESMStore();

    // The first id this client may use for its own records
    if (message.name.empty())
    {
        try
        {
            store.raiseDynamicCount(std::stoull(message.key));
            std::lock_guard lock(mRecordMutex);
            mHasRecordBlock = true;
        }
        catch (const std::exception& e)
        {
            LOG_MESSAGE_SIMPLE(TimedLog::LOG_ERROR, "Invalid Lua record id block %s: %s", message.key.c_str(), e.what());
        }
        return;
    }

    try
    {
        ESM::ESMReader reader;
        reader.open(std::make_unique<std::istringstream>(message.data), "Lua record " + message.name);
        while (reader.hasMoreRecs())
        {
            const ESM::NAME type = reader.getRecName();
            reader.getRecHeader();
            const ESM::RefId id = store.readSharedRecord(reader, type.toInt());
            if (id.empty())
                continue;
            std::lock_guard lock(mRecordMutex);
            mSharedRecords.insert(id);
            if (!message.key.empty())
                mSharedRecordsByContent.emplace(message.key, id);
        }
    }
    catch (const std::exception& e)
    {
        LOG_MESSAGE_SIMPLE(TimedLog::LOG_ERROR, "Failed to add Lua record %s: %s", message.name.c_str(), e.what());
    }
}

void LuaSync::updateLua(float dt)
{
    std::vector<LuaMessage> messages;
    {
        std::lock_guard lock(mMutex);
        messages.swap(mIncoming);
    }

    MWLua::LuaManager* lua = luaManager();
    const bool wasAuthority = mIsAuthority;
    auto toLocal = [this](const std::string& data) { return dataToLocal(data); };

    for (const LuaMessage& message : messages)
    {
        try
        {
            switch (message.kind)
            {
                case LuaMessage::CONFIG:
                    // The server's storage snapshot follows the policy
                    if (!mHasConfig)
                        lua->mpClearGlobalStorage();
                    applyConfig(message.name);
                    break;
                case LuaMessage::AUTHORITY:
                    mIsAuthority = message.target.kind == NetObjectId::PLAYER && message.target.guid == localGuid();
                    LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "Lua world authority: %s",
                        mIsAuthority ? "this client" : "another player");
                    break;
                case LuaMessage::GLOBAL_STATE:
                    mPendingAuthorityState = message.data;
                    mHasPendingAuthorityState = true;
                    break;
                case LuaMessage::REQUEST_STATE:
                    sendGlobalState();
                    break;
                case LuaMessage::AUTHORITY_EVENTS:
                {
                    mAuthorityEvents.clear();
                    std::string_view rest = message.data;
                    while (!rest.empty())
                    {
                        const std::size_t end = rest.find('\n');
                        if (end != 0)
                            mAuthorityEvents.emplace(rest.substr(0, end));
                        rest = end == std::string_view::npos ? std::string_view() : rest.substr(end + 1);
                    }
                    mHasAuthorityEvents = true;
                    break;
                }
                case LuaMessage::CLIENT_GLOBAL_STATE:
                    // Used when global scripts start, at the end of this update
                    mPendingClientGlobalState = message.data;
                    mHasPendingClientGlobalState = true;
                    mLastClientGlobalState = message.data;
                    break;
                case LuaMessage::PLAYER_NPC_DATA:
                    NpcMemory::receive(message.data);
                    break;
                case LuaMessage::PLAYER_STATE:
                    lua->mpLoadPlayerScripts(message.data);
                    mLastPlayerState = message.data;
                    mPlayerStateReceived = true;
                    break;
                case LuaMessage::LOCAL_STATE:
                {
                    const ESM::RefNum target = toLocalObject(message.target);
                    const MWWorld::Ptr ptr
                        = target.isSet() ? MWBase::Environment::get().getWorldModel()->getPtr(target) : MWWorld::Ptr();
                    if (!ptr.isEmpty())
                    {
                        lua->mpLoadLocalScripts(ptr, message.data);
                        mLastLocalStates[message.target.toString()] = std::hash<std::string>{}(message.data);
                    }
                    break;
                }
                case LuaMessage::GLOBAL_EVENT:
                    lua->mpDeliverGlobalEvent(
                        message.name, toLocal(message.data), (message.flags & LuaMessage::FLAG_AUTHORITY_ONLY) != 0);
                    break;
                case LuaMessage::LOCAL_EVENT:
                {
                    const ESM::RefNum target = toLocalObject(message.target);
                    if (target.isSet())
                        lua->mpDeliverLocalEvent(target, message.name, toLocal(message.data));
                    break;
                }
                case LuaMessage::ITEM_DATA:
                {
                    const ESM::RefNum target = toLocalObject(message.target);
                    if (target.isSet())
                        lua->mpSetItemData(target, message.name, message.data);
                    break;
                }
                case LuaMessage::EFFECT:
                {
                    if (CrimeSync::receive(message))
                        break;
                    ESM::RefNum target;
                    if (message.target.kind != NetObjectId::NONE)
                    {
                        target = toLocalObject(message.target);
                        if (!target.isSet())
                            break;
                    }
                    lua->mpApplyEffect(target, message.name, toLocal(message.data));
                    break;
                }
                case LuaMessage::REMOTE_CALL:
                {
                    if (CrimeSync::receive(message) || SpellSync::receive(message))
                        break;
                    const ESM::RefNum target = toLocalObject(message.target);
                    if (target.isSet())
                        lua->mpRemoteCall(target, message.name, toLocal(message.data));
                    break;
                }
                case LuaMessage::STORAGE_SET:
                {
                    const std::string data = toLocal(message.data);
                    mStorageHashes[message.name + '\x1f' + message.key] = std::hash<std::string>{}(data);
                    lua->mpSetStorageValue(message.name, message.key, data);
                    break;
                }
                case LuaMessage::STORAGE_RESET:
                    lua->mpResetStorageSection(message.name, toLocal(message.data));
                    break;
                default:
                    break;
            }
        }
        catch (const std::exception& e)
        {
            LOG_MESSAGE_SIMPLE(TimedLog::LOG_ERROR, "Failed to apply Lua message %s: %s", message.name.c_str(),
                e.what());
        }
    }

    if (!mHasConfig)
        return;

    // Player script state, once the server's stored state has been applied
    mPlayerStateTimer += dt;
    if (mPlayerStateReceived && mPlayerStateTimer >= sPlayerStateInterval)
    {
        mPlayerStateTimer = 0.f;
        std::string state = lua->mpSavePlayerScripts();
        if (state != mLastPlayerState)
        {
            mLastPlayerState = state;
            LuaMessage message;
            message.kind = LuaMessage::PLAYER_STATE;
            message.data = std::move(state);
            queue(std::move(message));
        }
        // Client mode global scripts handle this player's actions on this client, so their state is the player's
        if (mStartedGlobalScripts)
        {
            std::string globalState = lua->mpSaveClientGlobalScripts();
            if (globalState != mLastClientGlobalState)
            {
                mLastClientGlobalState = globalState;
                LuaMessage message;
                message.kind = LuaMessage::CLIENT_GLOBAL_STATE;
                message.data = std::move(globalState);
                queue(std::move(message));
            }
        }
    }

    // Local script state of the objects this client simulates
    mLocalStateTimer += dt;
    if (mLocalStateTimer >= sLocalStateInterval)
    {
        mLocalStateTimer = 0.f;
        lua->mpForEachSimulatedLocalScripts(
            [&](const MWWorld::Ptr& ptr) { onLocalScriptsSaved(ptr, lua->mpSaveLocalScripts(ptr)); });
    }

    if (mIsAuthority && hasAuthorityModeScripts())
    {
        mStateSaveTimer += dt;
        if (mStateSaveTimer >= sStateSaveInterval)
        {
            mStateSaveTimer = 0.f;
            sendGlobalState();
        }
    }

    // Starting every mod's scripts takes seconds with a large mod list: say so first, and give the message time to
    // be drawn. It stays for the frame after the start, where mods do the work they left for their first update
    constexpr int startFrame = 4;
    constexpr int startedFrame = startFrame + 3;
    if (mStartFrames <= startedFrame)
    {
        if (mStartFrames == 0)
            LuaWorldSync::post([] {
                MWBase::Environment::get().getWindowManager()->staticMessageBox(
                    "Starting the server's mods. The game stops responding for a few seconds.");
            });
        else if (mStartFrames == startedFrame)
            LuaWorldSync::post([] { MWBase::Environment::get().getWindowManager()->removeStaticMessageBox(); });
        if (mStartFrames++ < startFrame)
            return;
    }

    // Start global scripts once the policy is known, and restart them when this client gains or loses authority
    if (!mStartedGlobalScripts || wasAuthority != mIsAuthority)
    {
        if (wasAuthority && !mIsAuthority)
            sendGlobalState();

        const std::string* state = (mIsAuthority && mHasPendingAuthorityState) ? &mPendingAuthorityState : nullptr;
        const std::string* clientState = mHasPendingClientGlobalState ? &mPendingClientGlobalState : nullptr;
        // The server's storage snapshot came with the policy; this player's own settings fill its gaps
        if (!mStartedGlobalScripts)
            lua->mpRestoreLocalSettings();
        const auto start = std::chrono::steady_clock::now();
        const bool newWorld = lua->mpStartGlobalScripts(mIsAuthority, state, clientState);
        LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "Starting the mods' Lua scripts took %.2f s",
            std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count());
        mHasPendingClientGlobalState = false;
        mPendingClientGlobalState.clear();
        mStartedGlobalScripts = true;
        mHasPendingAuthorityState = false;
        mPendingAuthorityState.clear();
        mStateSaveTimer = 0.f;
        // A new authority announces its scripts' events on its next update
        mSentAuthorityEvents.clear();
        mAuthorityEventsTimer = 1000.f;
        // The server gets the new world's state at once, so a new authority doesn't start the world again
        if (newWorld)
            sendGlobalState();
    }

    if (mIsAuthority && mStartedGlobalScripts && hasAuthorityModeScripts())
        sendAuthorityEvents(dt);
}

void LuaSync::onLocalScriptsSaved(const MWWorld::Ptr& ptr, std::string data)
{
    if (!mHasConfig || !ptr.isInCell() || ptr.getCell()->getCell()->isEsm4())
        return;

    LuaMessage message;
    message.kind = LuaMessage::LOCAL_STATE;
    message.target = toNetObject(ptr.getCellRef().getRefNum());
    if (message.target.kind != NetObjectId::CONTENT && message.target.kind != NetObjectId::MP)
        return;

    // Only send states that changed since they were last sent or received
    const std::size_t hash = std::hash<std::string>{}(data);
    auto [it, inserted] = mLastLocalStates.try_emplace(message.target.toString(), hash);
    if (!inserted && it->second == hash)
        return;
    it->second = hash;

    message.cell = ptr.getCell()->getCell()->getEsm3().getShortDescription();
    message.data = std::move(data);
    queue(std::move(message));
}

void LuaSync::sendGlobalState()
{
    if (!hasAuthorityModeScripts())
        return;

    LuaMessage message;
    message.kind = LuaMessage::GLOBAL_STATE;
    message.data = luaManager()->mpSaveAuthorityScripts();
    mStateSaveTimer = 0.f;
    queue(std::move(message));
}

void LuaSync::update(float dt)
{
    NpcMemory::update(dt);

    std::vector<LuaMessage> outgoing;
    {
        std::lock_guard lock(mMutex);
        outgoing.swap(mOutgoing);
    }
    if (outgoing.empty())
        return;

    Worldstate* worldstate = Main::get().getNetworking()->getWorldstate();
    worldstate->luaMessages = std::move(outgoing);

    WorldstatePacket* packet = Main::get().getNetworking()->getWorldstatePacket(ID_LUA_MESSAGE);
    packet->setWorldstate(worldstate);
    packet->Send();
    worldstate->luaMessages.clear();
}
