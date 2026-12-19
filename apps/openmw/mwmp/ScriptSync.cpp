#include "ScriptSync.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <iterator>
#include <limits>
#include <sstream>

#include <components/compiler/locals.hpp>
#include <components/esm3/globalscript.hpp>
#include <components/esm3/loaddial.hpp>
#include <components/esm3/loadglob.hpp>
#include <components/esm3/loadinfo.hpp>
#include <components/esm3/loadscpt.hpp>
#include <components/esm3/loadsscr.hpp>
#include <components/misc/strings/algorithm.hpp>
#include <components/misc/strings/lower.hpp>
#include <components/openmw-mp/TimedLog.hpp>
#include <components/openmw-mp/Utils.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/scriptmanager.hpp"
#include "../mwbase/world.hpp"
#include "../mwscript/globalscripts.hpp"
#include "../mwscript/locals.hpp"
#include "../mwworld/cell.hpp"
#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/esmstore.hpp"
#include "../mwworld/refdata.hpp"
#include "../mwworld/worldmodel.hpp"

#include "LocalPlayer.hpp"
#include "LuaSync.hpp"
#include "LuaWorldSync.hpp"
#include "Main.hpp"
#include "Networking.hpp"
#include "ObjectList.hpp"
#include "PlayerList.hpp"
#include "Worldstate.hpp"

using namespace mwmp;

namespace
{
    // Global variables set by the scripts that run from the start, this long after they started, are their initial
    // values, which the world is past already
    constexpr float sSetupTime = 10.f;
    constexpr float sPlayerScriptInterval = 30.f;
    constexpr const char* sStateAction = "state";
    constexpr const char* sStopAction = "stop";
    constexpr const char* sSetAction = "set";

    float secondsSince(std::chrono::steady_clock::time_point time)
    {
        return std::chrono::duration<float>(std::chrono::steady_clock::now() - time).count();
    }

    std::string lowerId(const ESM::RefId& id)
    {
        return Misc::StringUtils::lowerCase(id.getRefIdString());
    }

    std::uint64_t localGuid()
    {
        return Main::get().getLocalPlayer()->guid.g;
    }

    bool isInMultiplayerCell(const MWWorld::Ptr& ptr)
    {
        return !ptr.isEmpty() && ptr.isInCell() && !ptr.getCell()->getCell()->isEsm4();
    }

    MWScript::GlobalScripts& globalScripts()
    {
        return MWBase::Environment::get().getScriptManager()->getGlobalScripts();
    }

    // The current value of a local variable, if the object has it
    bool readLocal(const MWWorld::Ptr& ptr, int type, int index, double& value)
    {
        const MWScript::Locals& locals = ptr.getRefData().getLocals();
        const std::size_t i = static_cast<std::size_t>(index);
        if (type == VARIABLE_TYPE::SHORT && i < locals.mShorts.size())
            value = locals.mShorts[i];
        else if (type == VARIABLE_TYPE::LONG && i < locals.mLongs.size())
            value = locals.mLongs[i];
        else if (type == VARIABLE_TYPE::FLOAT && i < locals.mFloats.size())
            value = locals.mFloats[i];
        else
            return false;
        return true;
    }

    std::vector<std::string_view> split(std::string_view text, char separator)
    {
        std::vector<std::string_view> parts;
        while (true)
        {
            const std::size_t end = text.find(separator);
            parts.push_back(text.substr(0, end));
            if (end == std::string_view::npos)
                return parts;
            text.remove_prefix(end + 1);
        }
    }

    template <class T>
    T parse(std::string_view text)
    {
        T value{};
        std::from_chars(text.data(), text.data() + text.size(), value);
        return value;
    }
}

ScriptSync& ScriptSync::get()
{
    static ScriptSync instance;
    return instance;
}

bool ScriptSync::Limiter::take(float longestRefill)
{
    const float passed = secondsSince(mLast);
    mLast = Clock::now();
    if (passed > 5.f * longestRefill)
        *this = Limiter();
    else
        mTokens = std::min(4.f, mTokens + passed / mRefill);
    if (mTokens < 1.f)
        return false;
    mTokens -= 1.f;
    if (mTokens < 1.f)
        mRefill = std::min(mRefill * 2.f, longestRefill);
    return true;
}

std::uint8_t ScriptSync::ScriptRules::get(int variableType, int index) const
{
    const auto& rules = variableType == VARIABLE_TYPE::SHORT ? mShorts
        : variableType == VARIABLE_TYPE::LONG               ? mLongs
                                                            : mFloats;
    return index >= 0 && static_cast<std::size_t>(index) < rules.size() ? rules[index] : RULE_NONE;
}

ESM::RefNum ScriptSync::getRefNum(const MWWorld::Ptr& ptr)
{
    if (!ptr.getCellRef().getRefNum().isSet())
        MWBase::Environment::get().getWorldModel()->registerPtr(ptr);
    return ptr.getCellRef().getRefNum();
}

bool ScriptSync::isActive()
{
    return mDetects && Main::isInitialized() && Main::get().getLocalPlayer()->isLoggedIn();
}

void ScriptSync::applySettings(const BaseWorldstate& settings)
{
    mDetects = settings.detectClientScripts;
    mListedScripts.clear();
    for (const std::string& id : settings.synchronizedClientScriptIds)
        mListedScripts.insert(Utils::toRefId(id));
    mListedGlobals.clear();
    for (const std::string& id : settings.synchronizedClientGlobalIds)
        mListedGlobals.insert(Misc::StringUtils::lowerCase(id));
    mIgnoredGlobals.clear();
    for (const std::string& id : settings.ignoredClientGlobalIds)
        mIgnoredGlobals.insert(Misc::StringUtils::lowerCase(id));
}

bool ScriptSync::isListedScript(const ESM::RefId& id) const
{
    return mListedScripts.contains(id);
}

bool ScriptSync::isListedGlobal(std::string_view id) const
{
    return mListedGlobals.contains(Misc::StringUtils::lowerCase(id));
}

void ScriptSync::startAnalysis()
{
    mAnalysisStarted = true;

    const MWWorld::ESMStore& store = *MWBase::Environment::get().getESMStore();

    // Copies, because the server can replace scripts while they are looked at
    std::vector<std::pair<std::string, std::string>> scripts;
    std::vector<std::string> results;
    std::unordered_set<std::string> globals;
    std::vector<std::string> startup{ "main" };
    for (const ESM::Script& script : store.get<ESM::Script>())
        scripts.emplace_back(lowerId(script.mId), script.mScriptText);
    for (const ESM::Dialogue& dialogue : store.get<ESM::Dialogue>())
    {
        for (const ESM::DialInfo& info : dialogue.mInfo)
        {
            if (!info.mResultScript.empty())
                results.push_back(info.mResultScript);
        }
    }
    for (const ESM::Global& global : store.get<ESM::Global>())
        globals.insert(lowerId(global.mId));
    for (const ESM::StartScript& script : store.get<ESM::StartScript>())
        startup.push_back(lowerId(script.mId));

    mPendingAnalysis = std::async(std::launch::async,
        [scripts = std::move(scripts), results = std::move(results), globals = std::move(globals),
            startup = std::move(startup)] {
            std::vector<ScriptAnalysis::Source> sources;
            sources.reserve(scripts.size() + results.size());
            for (const auto& [id, text] : scripts)
                sources.push_back({ false, id, text });
            for (const std::string& text : results)
                sources.push_back({ true, {}, text });
            return ScriptAnalysis::analyse(
                sources, [&](const std::string& name) { return globals.contains(name); }, startup);
        });
}

const ScriptAnalysis::Result* ScriptSync::getAnalysis()
{
    if (!mHasAnalysis)
    {
        if (!mAnalysisStarted)
            startAnalysis();
        if (!mPendingAnalysis.valid())
            return nullptr;
        // Takes about a second, and logging in takes longer
        try
        {
            mAnalysis = mPendingAnalysis.get();
        }
        catch (const std::exception& e)
        {
            LOG_MESSAGE_SIMPLE(TimedLog::LOG_ERROR, "Failed to look at the scripts: %s", e.what());
        }
        mHasAnalysis = true;
        const auto sharedGlobals = std::count_if(mAnalysis.mGlobals.begin(), mAnalysis.mGlobals.end(),
            [](const auto& entry) { return entry.second == ScriptAnalysis::GlobalScope::Shared; });
        const auto sharedScripts = std::count_if(mAnalysis.mScripts.begin(), mAnalysis.mScripts.end(),
            [](const auto& entry) { return entry.second.mIsSharedGlobalScript; });
        LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO,
            "Looked at %zu scripts: %zu of %zu global variables are shared, %zu global scripts run on one client",
            mAnalysis.mScripts.size(), static_cast<std::size_t>(sharedGlobals), mAnalysis.mGlobals.size(),
            static_cast<std::size_t>(sharedScripts));
    }
    return &mAnalysis;
}

const ScriptAnalysis::ScriptInfo* ScriptSync::getInfo(const ESM::RefId& script)
{
    const ScriptRules* rules = getRules(script);
    return rules != nullptr ? rules->mInfo : nullptr;
}

const ScriptSync::ScriptRules* ScriptSync::getRules(const ESM::RefId& script)
{
    if (script.empty() || !isActive())
        return nullptr;
    const auto [it, inserted] = mRules.try_emplace(script);
    ScriptRules& rules = it->second;
    if (inserted)
    {
        const ScriptAnalysis::Result* analysis = getAnalysis();
        const auto found = analysis->mScripts.find(lowerId(script));
        if (found != analysis->mScripts.end())
        {
            rules.mInfo = &found->second;
            const Compiler::Locals& locals = MWBase::Environment::get().getScriptManager()->getLocals(script);
            const auto read = [&](char type, std::vector<std::uint8_t>& into) {
                for (const std::string& name : locals.get(type))
                {
                    const std::string lower = Misc::StringUtils::lowerCase(name);
                    std::uint8_t rule = RULE_NONE;
                    if (found->second.mSharedLocals.contains(lower))
                        rule = found->second.mSettledLocals.contains(lower) ? RULE_SHARED | RULE_SETTLED : RULE_SHARED;
                    rules.mHasSharedLocals = rules.mHasSharedLocals || rule != RULE_NONE;
                    into.push_back(rule);
                }
            };
            read('s', rules.mShorts);
            read('l', rules.mLongs);
            read('f', rules.mFloats);
        }
    }
    return rules.mInfo != nullptr ? &rules : nullptr;
}

// Local variables

void ScriptSync::localsChanged(const MWWorld::Ptr& ptr, const ESM::RefId& script,
    const std::vector<LocalChange>& changes, unsigned short packetOrigin, const ESM::RefId& runningScript, bool sendAll)
{
    if (changes.empty() || !Main::isInitialized() || !isInMultiplayerCell(ptr)
        || !Main::get().getLocalPlayer()->isLoggedIn() || PlayerList::isDedicatedPlayer(ptr))
        return;

    const ScriptRules* rules = sendAll ? nullptr : getRules(script);
    if (!sendAll && (rules == nullptr || !rules->mHasSharedLocals))
        return;

    // Objects that only exist here can't be found by the others
    if (LuaSync::get().toNetObject(getRefNum(ptr)).kind == NetObjectId::NONE)
        return;

    const bool isOwnScript = packetOrigin == CLIENT_SCRIPT_LOCAL && runningScript == script;
    const bool isSimulated = LuaSync::isLocallySimulated(ptr);

    std::vector<LocalChange> sent;
    for (const LocalChange& change : changes)
    {
        if (change.mOldValue == change.mNewValue)
            continue;
        const std::uint8_t rule = sendAll ? static_cast<std::uint8_t>(RULE_SHARED) : rules->get(change.mType, change.mIndex);
        if (!(rule & RULE_SHARED))
            continue;
        // Timers in the scripts the server lists: only once per whole unit
        if (sendAll && change.mType == VARIABLE_TYPE::FLOAT
            && std::floor(change.mOldValue) == std::floor(change.mNewValue))
            continue;

        SentLocal& local = mLocals[{ getRefNum(ptr), change.mType, change.mIndex }];
        if ((rule & RULE_SETTLED) && isOwnScript)
        {
            local.mPassed.emplace_back(change.mOldValue, Clock::now());
            if (local.mPassed.size() > 8)
                local.mPassed.pop_front();
            if (!isSimulated)
                continue;
        }
        if (local.mLimiter.take(30.f))
        {
            local.mIsPending = false;
            sent.push_back(change);
        }
        else
        {
            local.mIsPending = true;
            local.mScript = runningScript;
            local.mPacketOrigin = packetOrigin;
        }
    }
    sendLocals(ptr, sent, packetOrigin, runningScript);
}

void ScriptSync::sendLocals(const MWWorld::Ptr& ptr, const std::vector<LocalChange>& changes,
    unsigned short packetOrigin, const ESM::RefId& script)
{
    if (changes.empty())
        return;
    ObjectList* objectList = Main::get().getNetworking()->getObjectList();
    objectList->reset();
    objectList->packetOrigin = static_cast<unsigned char>(packetOrigin);
    objectList->originClientScript = script.serializeText();
    for (const LocalChange& change : changes)
    {
        if (change.mType == VARIABLE_TYPE::FLOAT)
            objectList->addClientScriptLocal(ptr, change.mIndex, static_cast<float>(change.mNewValue));
        else
            objectList->addClientScriptLocal(ptr, change.mIndex, static_cast<int>(change.mNewValue),
                static_cast<VARIABLE_TYPE>(change.mType));
    }
    objectList->sendClientScriptLocal();
}

bool ScriptSync::acceptsLocal(const MWWorld::Ptr& ptr, int variableType, int index, double value)
{
    const auto found = mLocals.find({ getRefNum(ptr), variableType, index });
    if (found == mLocals.end())
        return true;
    // Both clients run the script, and this one is a step ahead: going back would repeat that step
    for (const auto& [passed, time] : found->second.mPassed)
    {
        if (passed == value && secondsSince(time) < 3.f)
            return false;
    }
    // What another player did last counts, not what this client still meant to send
    found->second.mIsPending = false;
    return true;
}

// Global variables

bool ScriptSync::globalChanging(std::string_view id, int variableType, double oldValue, double newValue,
    unsigned short packetOrigin, const ESM::RefId& runningScript, bool sendAlways)
{
    if (!Main::isInitialized() || !Main::get().getLocalPlayer()->isLoggedIn())
        return true;

    const std::string name = Misc::StringUtils::lowerCase(id);

    if (packetOrigin == CLIENT_SCRIPT_GLOBAL && mScriptTime < sSetupTime && mDetects && mReceivedGlobals.contains(name)
        && getAnalysis()->mStartupScripts.contains(lowerId(runningScript)))
        return false;

    const bool isListed = sendAlways || mListedGlobals.contains(name);
    bool isShared = false;
    if (!isListed)
    {
        if (!mDetects || mIgnoredGlobals.contains(name))
            return true;
        const auto& scopes = getAnalysis()->mGlobals;
        const auto found = scopes.find(name);
        if (found == scopes.end() || found->second == ScriptAnalysis::GlobalScope::None)
            return true;
        isShared = found->second == ScriptAnalysis::GlobalScope::Shared;
    }
    else if (variableType == VARIABLE_TYPE::FLOAT && std::floor(oldValue) == std::floor(newValue))
        return true;

    SentGlobal& global = mGlobals[name];
    global.mType = variableType;
    global.mIsShared = isShared;
    if (global.mLimiter.take(30.f))
    {
        global.mIsPending = false;
        Main::get().getNetworking()->getWorldstate()->sendClientGlobal(name, variableType, newValue, isShared);
    }
    else
        global.mIsPending = true;
    return true;
}

void ScriptSync::globalReceived(const std::string& id)
{
    const std::string name = Misc::StringUtils::lowerCase(id);
    mReceivedGlobals.insert(name);
    if (const auto found = mGlobals.find(name); found != mGlobals.end())
        found->second.mIsPending = false;
}

// Enable, Disable, Lock and Unlock

bool ScriptSync::requestsState(
    const MWWorld::Ptr& ptr, bool enabled, unsigned short packetOrigin, const ESM::RefId& script)
{
    return requestsChange(ptr, false, enabled ? 1 : 0, ptr.getRefData().isEnabled() ? 1 : 0, packetOrigin, script);
}

bool ScriptSync::requestsLock(const MWWorld::Ptr& ptr, int level, unsigned short packetOrigin, const ESM::RefId& script)
{
    const int current = ptr.getCellRef().isLocked() ? ptr.getCellRef().getLockLevel() : 0;
    return requestsChange(ptr, true, level, current, packetOrigin, script);
}

bool ScriptSync::requestsChange(const MWWorld::Ptr& ptr, bool isLock, int wanted, int current,
    unsigned short packetOrigin, const ESM::RefId& script)
{
    if (packetOrigin == CLIENT_CONSOLE || packetOrigin == CLIENT_DIALOGUE)
        return true;

    // Whether something is shown can only depend on one answer to how close players are
    if (asksAboutEveryPlayer(packetOrigin, script) && packetOrigin == CLIENT_SCRIPT_LOCAL
        && !LuaSync::isLocallySimulated(ptr))
        return false;

    const std::pair<ESM::RefNum, bool> key{ getRefNum(ptr), isLock };
    const auto found = mRequests.find(key);
    if (wanted == current)
    {
        // The object is already like that. What was asked before and is still waiting isn't wanted any more, unless
        // it's another script that wants it
        if (found != mRequests.end() && found->second.mScript == script)
            found->second.mIsPending = false;
        return false;
    }

    Request& request = found != mRequests.end() ? found->second : mRequests[key];
    // Sent, and the server's answer is on its way
    if (request.mWanted == wanted && secondsSince(request.mSent) < 2.f)
        return false;

    const bool isNew = request.mWanted != wanted || !request.mIsPending;
    request.mWanted = wanted;
    request.mScript = script;
    request.mPacketOrigin = packetOrigin;
    if (isNew && request.mLimiter.take(60.f))
    {
        request.mIsPending = false;
        request.mSent = Clock::now();
        return true;
    }
    request.mIsPending = true;
    return false;
}

void ScriptSync::sendRequest(const MWWorld::Ptr& ptr, bool isLock, const Request& request)
{
    ObjectList* objectList = Main::get().getNetworking()->getObjectList();
    objectList->reset();
    objectList->packetOrigin = static_cast<unsigned char>(request.mPacketOrigin);
    objectList->originClientScript = request.mScript.serializeText();
    if (isLock)
    {
        objectList->addObjectLock(ptr, request.mWanted);
        objectList->sendObjectLock();
    }
    else
    {
        objectList->addObjectState(ptr, request.mWanted != 0);
        objectList->sendObjectState();
    }
}

ScriptSync::ItemChange ScriptSync::getItemChange(
    const MWWorld::Ptr& ptr, unsigned short packetOrigin, const ESM::RefId& script)
{
    if (!isInMultiplayerCell(ptr) || PlayerList::isDedicatedPlayer(ptr)
        || ptr == MWBase::Environment::get().getWorld()->getPlayerPtr() || !Main::isInitialized()
        || !Main::get().getLocalPlayer()->isLoggedIn())
        return ItemChange::ApplyHere;
    if (packetOrigin == CLIENT_DIALOGUE)
        return ItemChange::Share;
    if (packetOrigin == CLIENT_SCRIPT_GLOBAL)
        return isSharedScript(script) ? ItemChange::Share : ItemChange::ApplyHere;
    const ScriptAnalysis::ScriptInfo* info = packetOrigin == CLIENT_SCRIPT_LOCAL ? getInfo(script) : nullptr;
    if (info == nullptr || !info->mSharesItems)
        return ItemChange::ApplyHere;
    if (info->mSettledItems && !LuaSync::isLocallySimulated(ptr))
        return ItemChange::LeaveToOthers;
    return ItemChange::Share;
}

// Moving objects

void ScriptSync::objectMoved(const MWWorld::Ptr& ptr, unsigned short packetOrigin, const ESM::RefId& script)
{
    // Actors and players send their position themselves
    if (!isActive() || !isInMultiplayerCell(ptr) || ptr.getClass().isActor())
        return;
    if (packetOrigin == CLIENT_SCRIPT_GLOBAL)
    {
        if (!isSharedScript(script))
            return;
    }
    else if (packetOrigin == CLIENT_SCRIPT_LOCAL)
    {
        const ScriptAnalysis::ScriptInfo* info = getInfo(script);
        if (info == nullptr || !info->mMovesWithSharedState || !LuaSync::isLocallySimulated(ptr))
            return;
    }
    else if (packetOrigin != CLIENT_DIALOGUE)
        return;
    const auto [it, inserted] = mMoved.try_emplace(getRefNum(ptr));
    it->second.mTouched = Clock::now();
    if (inserted)
        it->second.mPosition = it->second.mSentPosition = ptr.getRefData().getPosition();
}

void ScriptSync::sendRestingObjects()
{
    for (auto it = mMoved.begin(); it != mMoved.end();)
    {
        MovedObject& object = it->second;
        const MWWorld::Ptr ptr = MWBase::Environment::get().getWorldModel()->getPtr(it->first);
        if (!isInMultiplayerCell(ptr))
        {
            it = mMoved.erase(it);
            continue;
        }
        const ESM::Position& position = ptr.getRefData().getPosition();
        if (!(position == object.mPosition))
        {
            object.mPosition = position;
            object.mLastMove = Clock::now();
        }
        else if (secondsSince(object.mLastMove) >= 0.5f)
        {
            if (!(position == object.mSentPosition))
            {
                if (object.mLimiter.take(60.f))
                {
                    object.mSentPosition = position;
                    LuaWorldSync::sendMoveAndRotate(ptr);
                }
            }
            // Kept for a while, so something that goes back and forth doesn't start over
            else if (secondsSince(object.mTouched) > 300.f)
            {
                it = mMoved.erase(it);
                continue;
            }
        }
        ++it;
    }
}

// Scripts that ask about players

bool ScriptSync::asksAboutEveryPlayer(unsigned short packetOrigin, const ESM::RefId& script)
{
    if (packetOrigin == CLIENT_SCRIPT_GLOBAL)
        return isSharedScript(script);
    if (packetOrigin != CLIENT_SCRIPT_LOCAL)
        return false;
    const ScriptAnalysis::ScriptInfo* info = getInfo(script);
    return info != nullptr && info->mSwitchesByProximity;
}

bool ScriptSync::isAnyPlayerInCell(std::string_view cellName)
{
    const MWBase::World& world = *MWBase::Environment::get().getWorld();
    for (const MWWorld::Ptr& player : PlayerList::getPlayerPtrs())
    {
        const std::string_view current = world.getCellName(player.getCell());
        if (Misc::StringUtils::ciCompareLen(cellName, current, cellName.length()) == 0)
            return true;
    }
    return false;
}

float ScriptSync::getNearestPlayerDistance(const MWWorld::Ptr& from, float localDistance)
{
    if (!from.isInCell())
        return localDistance;
    float nearest = localDistance;
    for (const MWWorld::Ptr& player : PlayerList::getPlayerPtrs())
    {
        if (player.getCell()->getCell()->getWorldSpace() != from.getCell()->getCell()->getWorldSpace())
            continue;
        nearest = std::min(nearest,
            (player.getRefData().getPosition().asVec3() - from.getRefData().getPosition().asVec3()).length());
    }
    return nearest;
}

// Global scripts

bool ScriptSync::isSharedScript(const ESM::RefId& script)
{
    const ScriptAnalysis::ScriptInfo* info = getInfo(script);
    return info != nullptr && info->mIsSharedGlobalScript;
}

bool ScriptSync::holdsGlobalScripts()
{
    // Scripts that run from the start set up a new game. They wait until the world's variables and the state this
    // player's scripts had last time are here, so they don't set it up again
    return Main::isInitialized() && !mScriptsStarted;
}

bool ScriptSync::runsHere(const ESM::RefId& script)
{
    if (mSharedScripts.empty() || !mDetects)
        return true;
    const auto found = mSharedScripts.find(script);
    return found == mSharedScripts.end() || found->second.mOwner == localGuid();
}

bool ScriptSync::scriptStarting(const ESM::RefId& script)
{
    if (!isSharedScript(script))
        return true;
    SharedScript& shared = mSharedScripts[script];
    if (shared.mRunning)
        return shared.mOwner == localGuid();
    shared.mRunning = true;
    shared.mOwner = localGuid();
    shared.mWasSent = false;
    return true;
}

void ScriptSync::scriptStopping(const ESM::RefId& script)
{
    const auto found = mSharedScripts.find(script);
    if (found == mSharedScripts.end() || !found->second.mRunning)
        return;
    if (found->second.mOwner == localGuid())
        return; // noticed by updateSharedScripts
    found->second.mRunning = false;
    LuaMessage message;
    message.kind = LuaMessage::SCRIPT_STATE;
    message.name = script.serializeText();
    message.key = sStopAction;
    LuaSync::get().queue(std::move(message));
}

void ScriptSync::globalScriptVariableSet(const ESM::RefId& script, std::string_view name, double value)
{
    const auto found = mSharedScripts.find(script);
    if (found == mSharedScripts.end() || !found->second.mRunning || found->second.mOwner == localGuid())
        return;
    LuaMessage message;
    message.kind = LuaMessage::SCRIPT_STATE;
    message.name = script.serializeText();
    message.key = sSetAction;
    std::ostringstream data;
    data << name << '=' << value;
    message.data = data.str();
    LuaSync::get().queue(std::move(message));
}

std::string ScriptSync::saveScript(const ESM::GlobalScript& script, bool withFloats)
{
    // id, running, target id, target object, then the variables
    std::ostringstream line;
    line << script.mId.serializeText() << '\t' << (script.mRunning ? 1 : 0) << '\t' << script.mTargetId.serializeText()
         << '\t';
    const NetObjectId target
        = script.mTargetRef.isSet() ? LuaSync::get().toNetObject(script.mTargetRef) : NetObjectId();
    line << static_cast<int>(target.kind) << ' ' << target.refNumIndex << ' ' << target.contentFile << ' '
         << target.mpNum << ' ' << target.guid;
    for (const auto& [name, value] : script.mLocals.mVariables)
    {
        if (value.getType() == ESM::VT_Float)
        {
            if (withFloats)
                line << '\t' << name << "=f" << value.getFloat();
        }
        else
            line << '\t' << name << "=i" << value.getInteger();
    }
    return line.str();
}

bool ScriptSync::readScript(std::string_view line, ESM::GlobalScript& script)
{
    const std::vector<std::string_view> parts = split(line, '\t');
    if (parts.size() < 4)
        return false;
    script.mId = ESM::RefId::deserializeText(parts[0]);
    script.mRunning = parts[1] == "1";
    script.mTargetId = ESM::RefId::deserializeText(parts[2]);
    script.mTargetRef = ESM::RefNum();
    const std::vector<std::string_view> target = split(parts[3], ' ');
    if (target.size() == 5)
    {
        NetObjectId id;
        id.kind = static_cast<NetObjectId::Kind>(parse<int>(target[0]));
        id.refNumIndex = parse<std::uint32_t>(target[1]);
        id.contentFile = parse<std::int32_t>(target[2]);
        id.mpNum = parse<std::uint32_t>(target[3]);
        id.guid = parse<std::uint64_t>(target[4]);
        if (id.kind != NetObjectId::NONE)
            script.mTargetRef = LuaSync::get().toLocalObject(id);
    }
    for (std::size_t i = 4; i < parts.size(); ++i)
    {
        const std::size_t equals = parts[i].find('=');
        if (equals == std::string_view::npos || equals + 1 >= parts[i].size())
            continue;
        const std::string_view text = parts[i].substr(equals + 2);
        ESM::Variant value;
        if (parts[i][equals + 1] == 'f')
        {
            value.setType(ESM::VT_Float);
            value.setFloat(parse<float>(text));
        }
        else
        {
            value.setType(ESM::VT_Int);
            value.setInteger(parse<int>(text));
        }
        script.mLocals.mVariables.emplace_back(std::string(parts[i].substr(0, equals)), value);
    }
    return true;
}

void ScriptSync::receive(const LuaMessage& message)
{
    try
    {
        if (message.kind == LuaMessage::PLAYER_SCRIPTS)
        {
            for (std::string_view line : split(message.data, '\n'))
            {
                ESM::GlobalScript script;
                if (readScript(line, script))
                    globalScripts().restore(script);
            }
            mSentPlayerScripts = message.data;
            mHasPlayerScripts = true;
            return;
        }

        const ESM::RefId id = ESM::RefId::deserializeText(message.name);
        SharedScript& shared = mSharedScripts[id];
        if (message.key == sStateAction)
        {
            const bool wasMine = shared.mRunning && shared.mOwner == localGuid();
            const std::uint64_t owner = message.target.kind == NetObjectId::PLAYER ? message.target.guid : 0;
            const bool running = (message.flags & LuaMessage::FLAG_RUNNING) != 0;
            // The server confirms what this client runs already
            if (wasMine && owner == localGuid() && running)
                return;
            shared.mRunning = running;
            shared.mOwner = owner;
            shared.mWasSent = true;
            shared.mSentState.clear();
            shared.mSentNumbers.clear();
            ESM::GlobalScript script;
            if (readScript(message.data, script))
            {
                script.mRunning = running;
                globalScripts().restore(script);
            }
        }
        else if (message.key == sStopAction)
            globalScripts().removeScript(id);
        else if (message.key == sSetAction)
        {
            const std::size_t equals = message.data.find('=');
            if (equals != std::string::npos)
                globalScripts().getLocals(id).setVar(id, Misc::StringUtils::lowerCase(message.data.substr(0, equals)),
                    parse<double>(std::string_view(message.data).substr(equals + 1)));
        }
    }
    catch (const std::exception& e)
    {
        LOG_MESSAGE_SIMPLE(
            TimedLog::LOG_WARN, "Failed to apply the state of script %s: %s", message.name.c_str(), e.what());
    }
}

void ScriptSync::sendSharedScript(const ESM::RefId& id, SharedScript& script, bool force)
{
    const std::optional<ESM::GlobalScript> state = globalScripts().save(id);
    if (!state.has_value())
        return;
    const bool running = state->mRunning;
    const bool runningChanged = running != script.mRunning || !script.mWasSent;
    std::string numbers = saveScript(*state, false);
    const bool numbersChanged = numbers != script.mSentNumbers;
    if (!force && !runningChanged && !(numbersChanged && secondsSince(script.mLastSent) >= 1.f)
        && secondsSince(script.mLastSent) < 10.f)
        return;
    std::string data = saveScript(*state, true);
    if (!force && !runningChanged && data == script.mSentState)
        return;

    script.mRunning = running;
    script.mWasSent = true;
    script.mSentNumbers = std::move(numbers);
    script.mSentState = data;
    script.mLastSent = Clock::now();

    LuaMessage message;
    message.kind = LuaMessage::SCRIPT_STATE;
    message.name = id.serializeText();
    message.key = sStateAction;
    message.flags = running ? LuaMessage::FLAG_RUNNING : LuaMessage::FLAG_NONE;
    message.target.kind = NetObjectId::PLAYER;
    message.target.guid = localGuid();
    message.data = std::move(data);
    LuaSync::get().queue(std::move(message));
}

void ScriptSync::updateSharedScripts()
{
    // Also the ones started without StartScript, such as by the console of the server
    for (const auto& [id, script] : globalScripts().getScripts())
    {
        if (script->mRunning && !mSharedScripts.contains(id) && isSharedScript(id))
        {
            SharedScript& shared = mSharedScripts[id];
            shared.mRunning = true;
            shared.mOwner = localGuid();
        }
    }
    for (auto& [id, script] : mSharedScripts)
    {
        // A script that has stopped keeps its owner here, so the end of it is sent as well
        if (script.mOwner == localGuid() && (script.mRunning || !script.mWasSent))
            sendSharedScript(id, script, false);
    }
}

void ScriptSync::updatePlayerScripts(float dt)
{
    mPlayerScriptTimer += dt;
    if (mPlayerScriptTimer < 3.f)
        return;

    // Whether a script runs matters at once, the rest is mostly timers
    std::string running;
    std::vector<ESM::RefId> ids;
    for (const auto& [id, script] : globalScripts().getScripts())
    {
        if (isSharedScript(id))
            continue;
        ids.push_back(id);
    }
    std::sort(ids.begin(), ids.end());
    for (const ESM::RefId& id : ids)
    {
        if (globalScripts().isRunning(id))
            running += id.serializeText() + '\n';
    }
    if (running == mSentRunningScripts && mPlayerScriptTimer < sPlayerScriptInterval)
        return;
    mPlayerScriptTimer = 0.f;
    mSentRunningScripts = std::move(running);

    std::string data;
    for (const ESM::RefId& id : ids)
    {
        if (const std::optional<ESM::GlobalScript> state = globalScripts().save(id))
        {
            if (!data.empty())
                data += '\n';
            data += saveScript(*state, true);
        }
    }
    if (data == mSentPlayerScripts)
        return;
    mSentPlayerScripts = data;
    LuaMessage message;
    message.kind = LuaMessage::PLAYER_SCRIPTS;
    message.data = std::move(data);
    LuaSync::get().queue(std::move(message));
}

void ScriptSync::sendPending()
{
    const MWBase::World& world = *MWBase::Environment::get().getWorld();
    MWWorld::WorldModel& worldModel = *MWBase::Environment::get().getWorldModel();

    for (auto& [key, local] : mLocals)
    {
        if (!local.mIsPending || !local.mLimiter.take(30.f))
            continue;
        local.mIsPending = false;
        const auto& [object, type, index] = key;
        const MWWorld::Ptr ptr = worldModel.getPtr(object);
        double value = 0.0;
        if (isInMultiplayerCell(ptr) && readLocal(ptr, type, index, value))
            sendLocals(ptr, { { type, index, value, value } }, local.mPacketOrigin, local.mScript);
    }

    for (auto& [name, global] : mGlobals)
    {
        if (!global.mIsPending || !global.mLimiter.take(30.f))
            continue;
        global.mIsPending = false;
        const double value
            = global.mType == VARIABLE_TYPE::FLOAT ? world.getGlobalFloat(name) : world.getGlobalInt(name);
        Main::get().getNetworking()->getWorldstate()->sendClientGlobal(name, global.mType, value, global.mIsShared);
    }

    for (auto& [key, request] : mRequests)
    {
        if (!request.mIsPending || !request.mLimiter.take(60.f))
            continue;
        request.mIsPending = false;
        const auto& [object, isLock] = key;
        const MWWorld::Ptr ptr = worldModel.getPtr(object);
        if (!isInMultiplayerCell(ptr))
            continue;
        const int current = isLock ? (ptr.getCellRef().isLocked() ? ptr.getCellRef().getLockLevel() : 0)
                                   : (ptr.getRefData().isEnabled() ? 1 : 0);
        if (current == request.mWanted)
            continue;
        request.mSent = Clock::now();
        sendRequest(ptr, isLock, request);
    }

    // Objects from cells that were left long ago
    constexpr std::size_t tooMany = 20000;
    if (mLocals.size() > tooMany)
        std::erase_if(mLocals, [](const auto& entry) {
            return !entry.second.mIsPending && secondsSince(entry.second.mLimiter.mLast) > 300.f;
        });
    if (mRequests.size() > tooMany)
        std::erase_if(mRequests, [](const auto& entry) {
            return !entry.second.mIsPending && secondsSince(entry.second.mLimiter.mLast) > 600.f;
        });
}

void ScriptSync::update(float dt)
{
    if (!mAnalysisStarted)
        startAnalysis();

    if (!Main::get().getLocalPlayer()->isLoggedIn())
        return;

    mLoggedInTime += dt;
    if (!mScriptsStarted)
    {
        // The world's variables arrive right after the character
        if (mLoggedInTime < 2.f || (!mHasPlayerScripts && mLoggedInTime < 15.f))
            return;
        if (!mHasPlayerScripts)
            LOG_MESSAGE_SIMPLE(TimedLog::LOG_WARN, "The server never sent the state of this player's scripts");
        mScriptsStarted = true;
    }
    mScriptTime += dt;

    mTimer += dt;
    if (mTimer < 0.25f)
        return;
    mTimer = 0.f;

    sendPending();
    if (!mDetects)
        return;
    sendRestingObjects();
    updateSharedScripts();
    // Without the stored state this would replace it
    if (mHasPlayerScripts)
        updatePlayerScripts(0.25f);
}
