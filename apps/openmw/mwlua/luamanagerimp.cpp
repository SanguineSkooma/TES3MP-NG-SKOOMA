#include "luamanagerimp.hpp"

#include "objectbindings.hpp" // tes3mp addition, mpApplyPlayerCall

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <functional>

#include <MyGUI_InputManager.h>

#include <sol/object.hpp>
#include <sol/table.hpp>
#include <sol/types.hpp>

#include <components/debug/debuglog.hpp>

#include <components/esm/luascripts.hpp>
#include <components/esm3/effectlist.hpp>
#include <components/esm3/esmreader.hpp>
#include <components/esm3/esmwriter.hpp>

#include <components/misc/framestats.hpp>
#include <components/settings/values.hpp>

#include <components/l10n/manager.hpp>

#include <components/lua/util.hpp>
#include <components/lua_ui/registerscriptsettings.hpp>
#include <components/lua_ui/util.hpp>

#include "../mwbase/windowmanager.hpp"
#include "../mwbase/world.hpp"

#include "../mwrender/bonegroup.hpp"
#include "../mwrender/postprocessor.hpp"

#include "../mwworld/datetimemanager.hpp"
#include "../mwworld/esmstore.hpp"
#include "../mwworld/player.hpp"
#include "../mwworld/ptr.hpp"
#include "../mwworld/scene.hpp"
#include "../mwworld/worldmodel.hpp"

#include "luabindings.hpp"
#include "playerscripts.hpp"
#include "types/types.hpp"
#include "userdataserializer.hpp"

/*
    Start of tes3mp addition

    Include additional headers for multiplayer purposes
*/
#include "../mwmp/LuaSync.hpp"
#include "../mwmp/PlayerList.hpp"
#include "../mwmp/LuaEffects.hpp"
#include "itemdata.hpp"
#include "../mwmp/Main.hpp"
#include "../mwmp/LocalPlayer.hpp"
#include <components/misc/strings/algorithm.hpp>
#include "../mwmp/CellController.hpp"
#include "../mwmp/LocalActor.hpp"
#include "../mwmp/MechanicsHelper.hpp"
/*
    End of tes3mp addition
*/

namespace MWLua
{
    namespace
    {
        struct BoolScopeGuard
        {
            bool& mValue;
            BoolScopeGuard(bool& value)
                : mValue(value)
            {
                mValue = true;
            }

            ~BoolScopeGuard() { mValue = false; }
        };

        LocalScripts* asLocal(const LuaUtil::ScriptsContainerWeakPtr& ptr)
        {
            auto scripts = static_cast<LocalScripts*>(*ptr);
            if (scripts == nullptr)
                Log(Debug::Warning) << "Found local Lua script that outlived its object";
            return scripts;
        }

        // std::less rather than <: comparing pointers into unrelated objects with < is
        // unspecified, and lower_bound needs an order it can rely on.
        auto findActive(std::vector<LuaUtil::ScriptsContainerWeakPtr>& scripts, const LuaUtil::ScriptsContainer* target)
        {
            return std::lower_bound(scripts.begin(), scripts.end(), target,
                [](const LuaUtil::ScriptsContainerWeakPtr& e, const LuaUtil::ScriptsContainer* t) {
                    return std::less<const LuaUtil::ScriptsContainer*>{}(*e, t);
                });
        }

        void insertActive(std::vector<LuaUtil::ScriptsContainerWeakPtr>& scripts, LuaUtil::ScriptsContainerWeakPtr ptr)
        {
            const auto it = findActive(scripts, *ptr);
            if (it == scripts.end() || *(*it) != *ptr)
                scripts.insert(it, std::move(ptr));
        }

        // By index, not iterator: the bodies run script handlers, and a handler reaching
        // insertActive would reallocate underneath one.
        template <class F>
        void forEachActive(std::vector<LuaUtil::ScriptsContainerWeakPtr>& scripts, F&& f)
        {
            [[maybe_unused]] const std::size_t before = scripts.size();
            for (std::size_t i = 0; i < scripts.size(); ++i)
                f(asLocal(scripts[i]));
            assert(scripts.size() == before && "active local scripts changed while iterating");
        }
    }

    /*
        Start of tes3mp addition

        Replicates changes that the Lua world authority's global scripts make to global storage
    */
    class LuaManager::MpStorageListener : public LuaUtil::LuaStorage::Listener
    {
    public:
        explicit MpStorageListener(LuaManager& manager)
            : mManager(manager)
        {
        }

        void valueChanged(std::string_view section, std::string_view key, const sol::object& value) const override
        {
            if (!active(section))
                return;
            std::string data;
            if (value != sol::nil)
                data = LuaUtil::serialize(value, mManager.mGlobalSerializer.get());
            mwmp::LuaSync::get().onStorageValueChanged(
                section, key, std::move(data), mManager.mGlobalStorage.isPersistentSection(section));
        }

        void sectionReplaced(std::string_view section, const sol::optional<sol::table>& values) const override
        {
            if (!active(section))
                return;
            mwmp::LuaSync& sync = mwmp::LuaSync::get();
            sync.onStorageSectionReplaced(section, {});
            if (!values)
                return;
            const bool persistent = mManager.mGlobalStorage.isPersistentSection(section);
            for (const auto& [key, value] : *values)
            {
                if (key.get_type() != sol::type::string)
                    continue;
                sync.onStorageValueChanged(section, key.as<std::string_view>(),
                    LuaUtil::serialize(value, mManager.mGlobalSerializer.get()), persistent);
            }
        }

    private:
        bool active(std::string_view section) const
        {
            // Temporary sections hold per-client runtime data, such as the settings groups that built-in client mode
            // scripts register on every client. Other sections are shared from every client: client mode global
            // scripts (mods that handle each player's actions on that player's client) keep world data there too
            return mwmp::LuaSync::isEnabled() && !mManager.mMpApplyingStorage
                && !mManager.mGlobalStorage.isTemporarySection(section);
        }

        LuaManager& mManager;
    };

    namespace
    {
        // Saved state of global scripts on the network: scripts are identified by path, because script ids depend on
        // the order of omwscripts files
        void mpWriteString(std::string& out, std::string_view value)
        {
            const uint32_t size = static_cast<uint32_t>(value.size());
            out.append(reinterpret_cast<const char*>(&size), sizeof(size));
            out.append(value);
        }

        template <class T>
        void mpWriteValue(std::string& out, T value)
        {
            out.append(reinterpret_cast<const char*>(&value), sizeof(value));
        }

        struct MpReader
        {
            std::string_view mData;

            template <class T>
            T value()
            {
                if (mData.size() < sizeof(T))
                    throw std::runtime_error("Truncated Lua script state");
                T result;
                std::memcpy(&result, mData.data(), sizeof(T));
                mData.remove_prefix(sizeof(T));
                return result;
            }

            std::string string()
            {
                const uint32_t size = value<uint32_t>();
                if (mData.size() < size)
                    throw std::runtime_error("Truncated Lua script state");
                std::string result(mData.substr(0, size));
                mData.remove_prefix(size);
                return result;
            }
        };
    }
    /*
        End of tes3mp addition
    */

    static LuaUtil::LuaStateSettings createLuaStateSettings()
    {
        if (!Settings::lua().mLuaProfiler)
            LuaUtil::LuaState::disableProfiler();
        return { .mInstructionLimit = Settings::lua().mInstructionLimitPerCall,
            .mMemoryLimit = Settings::lua().mMemoryLimit,
            .mSmallAllocMaxSize = Settings::lua().mSmallAllocMaxSize,
            .mLogMemoryUsage = Settings::lua().mLogMemoryUsage };
    }

    LuaManager::LuaManager(const VFS::Manager* vfs, const std::filesystem::path& libsDir)
        : mLua(vfs, &mConfiguration, createLuaStateSettings())
    {
        Log(Debug::Info) << "Lua version: " << LuaUtil::getLuaVersion();
        mLua.addInternalLibSearchPath(libsDir);

        mGlobalSerializer = createUserdataSerializer(false);
        mLocalSerializer = createUserdataSerializer(true);
        mGlobalLoader = createUserdataSerializer(false, &mContentFileMapping);
        mLocalLoader = createUserdataSerializer(true, &mContentFileMapping);

        mGlobalScripts.setSerializer(mGlobalSerializer.get());

        mMpStorageListener = std::make_unique<MpStorageListener>(*this); // tes3mp addition
        mGlobalStorage.setListener(mMpStorageListener.get()); // tes3mp addition
    }

    LuaManager::~LuaManager()
    {
        LuaUi::clearSettings();
    }

    void LuaManager::initConfiguration(bool reload)
    {
        mConfiguration.init(MWBase::Environment::get().getESMStore()->getLuaScriptsCfg(), reload);
        Log(Debug::Verbose) << "Lua scripts configuration (" << mConfiguration.size() << " scripts):";
        for (size_t i = 0; i < mConfiguration.size(); ++i)
            Log(Debug::Verbose) << "#" << i << " " << LuaUtil::scriptCfgToString(mConfiguration[i]);
        mMenuScripts.setAutoStartConf(mConfiguration.getMenuConf());
        /*
            Start of tes3mp change (minor)

            Only run the global scripts that the server's script policy allows on this client
        */
        if (mwmp::LuaSync::isEnabled() && mwmp::LuaSync::get().hasConfig())
            mGlobalScripts.setAutoStartConf(mpGlobalConf(mwmp::LuaSync::get().isAuthority()));
        else
            mGlobalScripts.setAutoStartConf(mConfiguration.getGlobalConf());
        /*
            End of tes3mp change (minor)
        */
    }

    void LuaManager::initPreLoad()
    {
        mLua.protectedCall([&](LuaUtil::LuaView& view) {
            Context context;
            context.mType = Context::Load;
            context.mLuaManager = this;
            context.mLua = &mLua;

            for (const auto& [name, package] : initCommonPackages(context))
                mLua.addCommonPackage(name, package);

            for (const auto& [name, package] : initLoadPackages(context))
                mLoadScripts.addPackage(name, package);

            mLoadScripts.addPackage("openmw.storage", LuaUtil::LuaStorage::initLoadPackage(view, &mPlayerStorage));

            LuaUtil::LuaStorage::initLuaBindings(view);
        });
    }

    void LuaManager::contentFilesLoaded()
    {
        initConfiguration(false);
        mLoadScripts.setAutoStartConf(mConfiguration.getLoadConf());
        mLoadScripts.addAutoStartedScripts();
        mLoadScripts.contentFilesLoaded();
        mLoadScripts.removeAllScripts();
    }

    void LuaManager::initPostLoad()
    {
        mLua.protectedCall([&](LuaUtil::LuaView& view) {
            Context globalContext;
            globalContext.mType = Context::Global;
            globalContext.mLuaManager = this;
            globalContext.mLua = &mLua;
            globalContext.mObjectLists = &mObjectLists;
            globalContext.mLuaEvents = &mLuaEvents;
            globalContext.mSerializer = mGlobalSerializer.get();

            Context localContext = globalContext;
            localContext.mType = Context::Local;
            localContext.mSerializer = mLocalSerializer.get();

            Context menuContext = globalContext;
            menuContext.mType = Context::Menu;

            for (const auto& [name, package] : initGlobalPackages(globalContext))
            {
                if (name == "openmw.types")
                    mMpGlobalTypes = package; // tes3mp addition, for mpRemoteCall
                mGlobalScripts.addPackage(name, package);
            }
            for (const auto& [name, package] : initMenuPackages(menuContext))
                mMenuScripts.addPackage(name, package);

            mLocalPackages = initLocalPackages(localContext);

            mPlayerPackages = initPlayerPackages(localContext);
            mPlayerPackages.insert(mLocalPackages.begin(), mLocalPackages.end());

            mGlobalScripts.addPackage("openmw.storage", LuaUtil::LuaStorage::initGlobalPackage(view, &mGlobalStorage));
            mMenuScripts.addPackage(
                "openmw.storage", LuaUtil::LuaStorage::initMenuPackage(view, &mGlobalStorage, &mPlayerStorage));
            mLocalPackages["openmw.storage"] = LuaUtil::LuaStorage::initLocalPackage(view, &mGlobalStorage);
            mPlayerPackages["openmw.storage"]
                = LuaUtil::LuaStorage::initPlayerPackage(view, &mGlobalStorage, &mPlayerStorage);

            mPlayerStorage.setActive(true);
            mGlobalStorage.setActive(false);

            mInitialized = true;
            mMenuScripts.addAutoStartedScripts();
        });
    }

    void LuaManager::loadPermanentStorage(const std::filesystem::path& userConfigPath)
    {
        mPlayerStorage.setActive(true);
        mGlobalStorage.setActive(true);
        const auto globalPath = userConfigPath / "global_storage.bin";
        const auto playerPath = userConfigPath / "player_storage.bin";

        mLua.protectedCall([&](LuaUtil::LuaView& view) {
            if (std::filesystem::exists(globalPath))
                mGlobalStorage.load(view.sol(), globalPath);
            if (std::filesystem::exists(playerPath))
                mPlayerStorage.load(view.sol(), playerPath);
        });
    }

    void LuaManager::savePermanentStorage(const std::filesystem::path& userConfigPath)
    {
        mLua.protectedCall([&](LuaUtil::LuaView& view) {
            // tes3mp change (minor): global storage belongs to the server in multiplayer
            if (mGlobalScriptsStarted && !mwmp::LuaSync::isEnabled())
                mGlobalStorage.save(view.sol(), userConfigPath / "global_storage.bin");
            mPlayerStorage.save(view.sol(), userConfigPath / "player_storage.bin");
        });
    }

    void LuaManager::sendLocalEvent(
        const MWWorld::Ptr& target, const std::string& name, const std::optional<sol::table>& data)
    {
        LuaUtil::BinaryData binary = {};
        if (data)
        {
            binary = LuaUtil::serialize(*data, mLocalSerializer.get());
        }
        mLuaEvents.addLocalEvent({ getId(target), name, std::move(binary) });
    }

    void LuaManager::update()
    {
        if (mPlayer.isEmpty())
            return; // The game is not started yet.

        MWWorld::Ptr newPlayerPtr = MWBase::Environment::get().getWorld()->getPlayerPtr();
        if (!(getId(mPlayer) == getId(newPlayerPtr)))
            throw std::logic_error("Player RefNum was changed unexpectedly");
        if (!mPlayer.isInCell() || !newPlayerPtr.isInCell() || mPlayer.getCell() != newPlayerPtr.getCell())
        {
            mPlayer = newPlayerPtr; // player was moved to another cell, update ptr in registry
            MWBase::Environment::get().getWorldModel()->registerPtr(mPlayer);
        }

        mObjectLists.update();

        for (const LuaUtil::ScriptsContainerWeakPtr& ptr : mQueuedAutoStartedScripts)
        {
            LocalScripts* scripts = asLocal(ptr);
            if (scripts == nullptr)
                continue;
            /*
                tes3mp addition: in multiplayer the player's mod scripts start once the server sent their saved state
                (mpLoadPlayerScripts), so they start once, with "onLoad", and other objects' mod scripts start after
                the global scripts (mpStartDeferredLocalScripts), which they rely on. OpenMW's own scripts (camera,
                controls, UI, AI) start right away
            */
            const bool isPlayer = scripts == mPlayer.getRefData().getLuaScripts();
            if (mwmp::LuaSync::isEnabled() && (isPlayer || !mGlobalScriptsStarted))
            {
                scripts->mpStartScripts([this](int id) { return mpIsEngineScript(id); }, {});
                // mpLoadLocalScripts may have queued it already, with the state the server sent
                if (!isPlayer
                    && std::none_of(mMpDeferredLocalScripts.begin(), mMpDeferredLocalScripts.end(),
                        [&](const LuaUtil::ScriptsContainerWeakPtr& weak) { return asLocal(weak) == scripts; }))
                    mMpDeferredLocalScripts.push_back(ptr);
            }
            else
                scripts->addAutoStartedScripts();
        }
        mQueuedAutoStartedScripts.clear();

        std::erase_if(mActiveLocalScripts, [](const LuaUtil::ScriptsContainerWeakPtr& ptr) {
            LocalScripts* l = asLocal(ptr);
            return l == nullptr || l->getPtrOrEmpty().isEmpty() || l->getPtrOrEmpty().mRef->isDeleted();
        });

        mGlobalScripts.statsNextFrame();
        forEachActive(mActiveLocalScripts, [](LocalScripts* scripts) { scripts->statsNextFrame(); });

        /*
            Start of tes3mp addition

            Apply Lua messages from other clients, and only simulate the local scripts of objects this client
            is responsible for
        */
        if (mwmp::LuaSync::isEnabled())
        {
            mwmp::LuaSync::get().updateLua(MWBase::Environment::get().getFrameDuration());
            mpUpdateLocalScriptSimulation();
        }
        auto isSimulated = [this](LocalScripts* scripts) {
            return mMpSuspendedLocalScripts.empty() || !mMpSuspendedLocalScripts.contains(scripts);
        };
        /*
            End of tes3mp addition
        */

        mLuaEvents.finalizeEventBatch();

        MWWorld::DateTimeManager& timeManager = *MWBase::Environment::get().getWorld()->getTimeManager();
        const double realTime = LuaUtil::getRealTime();

        const bool timersPaused = timeManager.isPaused();
        const double simulationTime = timeManager.getSimulationTime();
        const double gameTime = timeManager.getGameTime();

        // Always process real-time timers (runs even when paused), but only process game/simulation timers when not
        // paused
        mMenuScripts.processTimers(simulationTime, gameTime, realTime, timersPaused);
        mGlobalScripts.processTimers(simulationTime, gameTime, realTime, timersPaused);
        forEachActive(mActiveLocalScripts, [&](LocalScripts* scripts) {
            if (isSimulated(scripts)) // tes3mp change (minor)
                scripts->processTimers(simulationTime, gameTime, realTime, timersPaused);
        });

        // Run event handlers for events that were sent before `finalizeEventBatch`.
        mLuaEvents.callEventHandlers();

        mLua.protectedCall([&](LuaUtil::LuaView& lua) {
            // Run queued callbacks
            for (CallbackWithData& c : mQueuedCallbacks)
                c.mCallback.tryCall(c.mArg);
            mQueuedCallbacks.clear();

            // Run engine handlers
            mEngineEvents.callEngineHandlers();
            bool isPaused = timeManager.isPaused();

            float frameDuration = MWBase::Environment::get().getFrameDuration();
            forEachActive(mActiveLocalScripts, [&](LocalScripts* scripts) {
                if (isSimulated(scripts)) // tes3mp change (minor)
                    scripts->update(isPaused ? 0 : frameDuration);
            });
            mGlobalScripts.update(isPaused ? 0 : frameDuration);

            mScriptTracker.unloadInactiveScripts(lua);
        });
    }

    bool LuaManager::gcStep(int steps)
    {
        return lua_gc(mLua.unsafeState(), LUA_GCSTEP, steps) == 1;
    }

    void LuaManager::objectTeleported(const MWWorld::Ptr& ptr)
    {
        if (ptr == mPlayer)
        {
            // For player run the onTeleported handler immediately,
            // so it can adjust camera position after teleporting.
            PlayerScripts* playerScripts = dynamic_cast<PlayerScripts*>(mPlayer.getRefData().getLuaScripts());
            // tes3mp change: what the handlers do is applied with the next batch, instead of failing when a script
            // caused the teleport
            if (playerScripts)
            {
                BoolScopeGuard teleportGuard(mRunningTeleportHandlers);
                playerScripts->onTeleported();
            }
        }
        else
            mEngineEvents.addToQueue(EngineEvents::OnTeleported{ getId(ptr) });
    }

    void LuaManager::questUpdated(const ESM::RefId& questId, int stage)
    {
        if (mPlayer.isEmpty())
            return; // The game is not started yet.
        PlayerScripts* playerScripts = dynamic_cast<PlayerScripts*>(mPlayer.getRefData().getLuaScripts());
        if (playerScripts)
        {
            playerScripts->onQuestUpdate(questId.serializeText(), stage);
        }
    }

    void LuaManager::synchronizedUpdate()
    {
        mLua.protectedCall([&](LuaUtil::LuaView&) { synchronizedUpdateUnsafe(); });
    }

    void LuaManager::synchronizedUpdateUnsafe()
    {
        if (mNewGameStarted)
        {
            mNewGameStarted = false;
            // Run onNewGame handler in synchronizedUpdate (at the beginning of the frame), so it
            // can teleport the player to the starting location before the first frame is rendered.
            mGlobalScripts.newGameStarted();
        }
        BoolScopeGuard updateGuard(mRunningSynchronizedUpdates);

        // tes3mp addition: the other players, for world.players, nearby.players and types.Player. Updated here, where
        // scripts don't run, because the network changes them
        if (mwmp::LuaSync::isEnabled() && !mPlayer.isEmpty())
        {
            const std::vector<MWWorld::Ptr> remotePlayers = mwmp::PlayerList::getPlayerPtrs();
            std::vector<ESM::RefId> ids;
            for (const MWWorld::Ptr& ptr : remotePlayers)
                ids.push_back(ptr.getCellRef().getRefId());
            mpSetRemotePlayerIds(std::move(ids));
            mObjectLists.mpSetPlayers(mPlayer, remotePlayers);
        }

        MWBase::WindowManager* windowManager = MWBase::Environment::get().getWindowManager();
        PlayerScripts* playerScripts
            = mPlayer.isEmpty() ? nullptr : dynamic_cast<PlayerScripts*>(mPlayer.getRefData().getLuaScripts());
        // We apply input events in `synchronizedUpdate` rather than in `update` in order to reduce input latency.
        {
            BoolScopeGuard processingGuard(mProcessingInputEvents);

            for (const auto& event : mMenuInputEvents)
                mMenuScripts.processInputEvent(event);
            mMenuInputEvents.clear();
            if (playerScripts && !windowManager->containsMode(MWGui::GM_MainMenu))
            {
                for (const auto& event : mInputEvents)
                    playerScripts->processInputEvent(event);
            }
            mInputEvents.clear();
            mLuaEvents.callMenuEventHandlers();
            float frameDuration = MWBase::Environment::get().getWorld()->getTimeManager()->isPaused()
                ? 0.f
                : MWBase::Environment::get().getFrameDuration();
            mInputActions.update(frameDuration);
            mMenuScripts.onFrame(frameDuration);
            if (playerScripts)
                playerScripts->onFrame(frameDuration);
        }

        for (const auto& [message, mode] : mUIMessages)
            windowManager->messageBox(message, mode);
        mUIMessages.clear();
        for (auto& [msg, color] : mInGameConsoleMessages)
            windowManager->printToConsole(msg, "#" + color.toHex());
        mInGameConsoleMessages.clear();

        applyDelayedActions();

        if (mReloadAllScriptsRequested)
        {
            // Reloading right after `applyDelayedActions` to guarantee that no delayed actions are currently queued.
            reloadAllScriptsImpl();
            mReloadAllScriptsRequested = false;
        }

        if (mDelayedUiModeChangedArg)
        {
            if (playerScripts)
                playerScripts->uiModeChanged(*mDelayedUiModeChangedArg, true);
            mDelayedUiModeChangedArg = std::nullopt;
        }
    }

    void LuaManager::applyDelayedActions()
    {
        BoolScopeGuard applyingGuard(mApplyingDelayedActions);
        // tes3mp change: the player's onTeleported handlers run in here and may queue new actions
        std::vector<DelayedAction> actions;
        actions.swap(mActionQueue);
        for (DelayedAction& action : actions)
            action.apply();

        if (mTeleportPlayerAction)
            mTeleportPlayerAction->apply();
        mTeleportPlayerAction.reset();
    }

    void LuaManager::clear()
    {
        mActionQueue.clear();
        mTeleportPlayerAction.reset();
        LuaUi::clearGameInterface();
        for (const std::string& name : mUiResourceManager.gameCursorNames())
            MWBase::Environment::get().getWindowManager()->removeLuaCursor(name);
        mUiResourceManager.clearGameResources();
        MWBase::Environment::get().getWorld()->getPostProcessor()->disableDynamicShaders();
        mActiveLocalScripts.clear();
        mLuaEvents.clear();
        mEngineEvents.clear();
        mInputEvents.clear();
        mMenuInputEvents.clear();
        mObjectLists.clear();
        mGlobalScripts.removeAllScripts();
        mGlobalScriptsStarted = false;
        mNewGameStarted = false;
        mMpSuspendedLocalScripts.clear(); // tes3mp addition
        mMpDeferredLocalScripts.clear(); // tes3mp addition
        mMpDeferredLocalState.clear(); // tes3mp addition
        mMpDeferredRuntimeScripts.clear(); // tes3mp addition
        mMpDeferredPlayerScripts.reset(); // tes3mp addition
        mDelayedUiModeChangedArg = std::nullopt;
        if (!mPlayer.isEmpty())
        {
            mPlayer.getCellRef().unsetRefNum();
            mPlayer.getRefData().setLuaScripts(nullptr);
            mPlayer = MWWorld::Ptr();
        }
        mGlobalStorage.setActive(true);
        mGlobalStorage.clearTemporaryAndRemoveCallbacks();
        mGlobalStorage.setActive(false);
        mPlayerStorage.clearTemporaryAndRemoveCallbacks();
        mInputActions.clear();
        mInputTriggers.clear();
        mQueuedAutoStartedScripts.clear();
        clearObjectCaches(mLua.unsafeState());
        expireDynamicRecords(mLua.unsafeState());
        for (int i = 0; i < 5; ++i)
            lua_gc(mLua.unsafeState(), LUA_GCCOLLECT, 0);
    }

    void LuaManager::setupPlayer(const MWWorld::Ptr& ptr)
    {
        if (!mInitialized)
            return;
        if (!mPlayer.isEmpty())
            throw std::logic_error("Player is initialized twice");
        mObjectLists.objectAddedToScene(ptr);
        mObjectLists.setPlayer(ptr);
        mPlayer = ptr;
        LocalScripts* localScripts = ptr.getRefData().getLuaScripts();
        if (!localScripts)
        {
            localScripts = createLocalScripts(ptr);
            mQueuedAutoStartedScripts.push_back(localScripts->getWeakPointer());
        }
        insertActive(mActiveLocalScripts, localScripts->getWeakPointer());
        mEngineEvents.addToQueue(EngineEvents::OnActive{ getId(ptr) });
    }

    void LuaManager::newGameStarted()
    {
        mGlobalStorage.setActive(true);
        mInputEvents.clear();
        /*
            Start of tes3mp addition

            In multiplayer, global scripts start once the server has sent its Lua script policy,
            see mpStartGlobalScripts()
        */
        if (mwmp::LuaSync::isEnabled())
        {
            mGlobalScripts.setAutoStartConf({});
            mGlobalScripts.removeAllScripts();
            return;
        }
        /*
            End of tes3mp addition
        */
        mGlobalScripts.addAutoStartedScripts();
        mGlobalScriptsStarted = true;
        mNewGameStarted = true;
    }

    void LuaManager::gameLoaded()
    {
        mGlobalStorage.setActive(true);
        /*
            tes3mp change (major): in multiplayer the global scripts start once the server sent its script policy
            (mpStartGlobalScripts). Marking them started here, after a new game, started every object's and the
            player's mod scripts before their global scripts, settings and interfaces existed, and skipped onNewGame
        */
        if (!mwmp::LuaSync::isEnabled())
        {
            if (!mGlobalScriptsStarted)
                mGlobalScripts.addAutoStartedScripts();
            mGlobalScriptsStarted = true;
        }
        mMenuScripts.stateChanged();
    }

    void LuaManager::gameEnded()
    {
        // TODO: disable scripts and global storage when the game is actually unloaded
        // mGlobalStorage.setActive(false);
        mMenuScripts.stateChanged();
    }

    void LuaManager::noGame()
    {
        clear();
        mMenuScripts.stateChanged();
    }

    void LuaManager::uiModeChanged(const MWWorld::Ptr& arg)
    {
        if (mPlayer.isEmpty())
            return;
        ObjectId argId = arg.isEmpty() ? ObjectId() : getId(arg);
        if (mApplyingDelayedActions)
        {
            mDelayedUiModeChangedArg = argId;
            return;
        }
        PlayerScripts* playerScripts = dynamic_cast<PlayerScripts*>(mPlayer.getRefData().getLuaScripts());
        if (playerScripts)
            playerScripts->uiModeChanged(argId, false);
    }

    void LuaManager::viewportResized(int width, int height)
    {
        if (!mPlayer.isEmpty())
        {
            PlayerScripts* playerScripts = dynamic_cast<PlayerScripts*>(mPlayer.getRefData().getLuaScripts());
            if (playerScripts)
                playerScripts->onViewportResized(width, height);
        }

        mMenuScripts.onViewportResized(width, height);
    }

    void LuaManager::actorDied(const MWWorld::Ptr& actor)
    {
        if (actor.isEmpty())
            return;
        mLuaEvents.addLocalEvent({ getId(actor), "Died", {} });
    }

    void LuaManager::onDialogueResponse(
        const MWWorld::Ptr& actor, const ESM::DialInfo& info, const ESM::Dialogue& record)
    {
        mLua.protectedCall([&](LuaUtil::LuaView& view) {
            sol::table data = view.newTable();
            data["actor"] = LObject(actor);
            if (record.mType == ESM::Dialogue::Type::Greeting)
                data["type"] = "greeting";
            else if (record.mType == ESM::Dialogue::Type::Journal)
                data["type"] = "journal";
            else if (record.mType == ESM::Dialogue::Type::Persuasion)
                data["type"] = "persuasion";
            else if (record.mType == ESM::Dialogue::Type::Topic)
                data["type"] = "topic";
            else if (record.mType == ESM::Dialogue::Type::Voice)
                data["type"] = "voice";
            data["infoId"] = info.mId.serializeText();
            data["recordId"] = record.mId.serializeText();
            sendLocalEvent(mPlayer, "DialogueResponse", data);
        });
    }

    void LuaManager::applyMagicEffects(ESM::RefId id, const MWWorld::Ptr& caster, ESM::RefNum item,
        const MWWorld::Ptr& target, const std::vector<ESM::IndexedENAMstruct>& effects, bool ignoreReflect,
        bool ignoreSpellAbsorption, bool stackable, bool isReflect)
    {
        if (!target.isEmpty() && !effects.empty())
        {
            mLua.protectedCall([&](LuaUtil::LuaView& view) {
                // Preserve calculated magnitudes and durations, e.g. when consuming an ingredient.
                sol::table luaEffects = view.newTable();
                for (const ESM::IndexedENAMstruct& enam : effects)
                    luaEffects.add(view.sol().create_table_with("index", enam.mIndex, "magnitudeMin",
                        enam.mData.mMagnMin, "magnitudeMax", enam.mData.mMagnMax, "duration", enam.mData.mDuration));
                sol::table data = view.newTable();
                if (!caster.isEmpty())
                    data["caster"] = LObject(caster);
                if (!item.isZeroOrUnset())
                    data["item"] = LObject(item);
                data["id"] = id.serializeText();
                data["target"] = LObject(target);
                data["effects"] = luaEffects;
                data["ignoreReflect"] = ignoreReflect;
                data["ignoreSpellAbsorption"] = ignoreSpellAbsorption;
                data["stackable"] = stackable;
                data["isReflect"] = isReflect;
                sendLocalEvent(target, "ApplyMagicEffects", data);
            });
        }
    }

    void LuaManager::magicProjectileHit(ESM::RefId spellId, const MWWorld::Ptr& caster, ESM::RefNum item,
        const MWWorld::Ptr& victim, const osg::Vec3f& position, const osg::Vec3f& normal)
    {
        mLua.protectedCall([&](LuaUtil::LuaView& view) {
            sol::table projectile = view.newTable();
            sol::table hitResult = view.newTable();
            sol::table spellcast = view.newTable();
            hitResult["hit"] = true;
            hitResult["hitPos"] = position;
            hitResult["hitNormal"] = normal;
            if (!victim.isEmpty())
                hitResult["hitObject"] = GObject(victim);
            spellcast["id"] = spellId.serializeText();
            if (!caster.isEmpty())
                spellcast["caster"] = GObject(caster);
            if (item.isSet())
                spellcast["item"] = GObject(item);
            projectile["type"] = "Magic";
            projectile["userData"] = spellcast;

            mGlobalScripts.onProjectileHit(projectile, hitResult);
        });
    }

    void LuaManager::useItem(const MWWorld::Ptr& object, const MWWorld::Ptr& actor, bool force)
    {
        MWBase::Environment::get().getWorldModel()->registerPtr(object);
        mEngineEvents.addToQueue(EngineEvents::OnUseItem{ getId(actor), getId(object), force });
    }

    void LuaManager::objectDropped(
        const MWWorld::Ptr& object, const MWWorld::Ptr& actor, const osg::Vec3f& position, const osg::Quat& rotation)
    {
        MWBase::Environment::get().getWorldModel()->registerPtr(object);
        mEngineEvents.addToQueue(
            EngineEvents::OnDropped{ getId(object), getId(actor), position, LuaUtil::asTransform(rotation) });
    }

    void LuaManager::objectPlaced(
        const MWWorld::Ptr& object, const MWWorld::Ptr& actor, const osg::Vec3f& position, const osg::Quat& rotation)
    {
        MWBase::Environment::get().getWorldModel()->registerPtr(object);
        mEngineEvents.addToQueue(
            EngineEvents::OnPlaced{ getId(object), getId(actor), position, LuaUtil::asTransform(rotation) });
    }

    void LuaManager::animationTextKey(const MWWorld::Ptr& actor, const std::string& key)
    {
        auto pos = key.find(": ");
        if (pos != std::string::npos)
            mEngineEvents.addToQueue(
                EngineEvents::OnAnimationTextKey{ getId(actor), key.substr(0, pos), key.substr(pos + 2) });
    }

    void LuaManager::playAnimation(const MWWorld::Ptr& actor, const std::string& groupname,
        const MWRender::AnimPriority& priority, int blendMask, bool autodisable, float speedmult,
        std::string_view start, std::string_view stop, float startpoint, uint32_t loops, bool loopfallback)
    {
        mLua.protectedCall([&](LuaUtil::LuaView& view) {
            sol::table options = view.newTable();
            options["blendMask"] = blendMask;
            options["autoDisable"] = autodisable;
            options["speed"] = speedmult;
            options["startKey"] = start;
            options["stopKey"] = stop;
            options["startPoint"] = startpoint;
            options["loops"] = loops;
            options["forceLoop"] = loopfallback;

            bool priorityAsTable = false;
            for (uint32_t i = 1; i < MWRender::sNumBlendMasks; i++)
                if (priority[static_cast<MWRender::BoneGroup>(i)] != priority[static_cast<MWRender::BoneGroup>(0)])
                    priorityAsTable = true;
            if (priorityAsTable)
            {
                sol::table priorityTable = view.newTable();
                for (uint32_t i = 0; i < MWRender::sNumBlendMasks; i++)
                    priorityTable[static_cast<MWRender::BoneGroup>(i)] = priority[static_cast<MWRender::BoneGroup>(i)];
                options["priority"] = priorityTable;
            }
            else
                options["priority"] = priority[MWRender::BoneGroup_LowerBody];

            // mEngineEvents.addToQueue(event);
            //  Has to be called immediately, otherwise engine details that depend on animations playing immediately
            //  break.
            if (auto* scripts = actor.getRefData().getLuaScripts())
                scripts->onPlayAnimation(groupname, options);
        });
    }

    void LuaManager::animationEnded(const MWWorld::Ptr& actor, std::string_view groupname, float time, float completion,
        std::string_view startKey, std::string_view stopKey)
    {
        mEngineEvents.addToQueue(EngineEvents::OnAnimationEnded{
            getId(actor), std::string(groupname), std::string(startKey), std::string(stopKey), time, completion });
    }

    void LuaManager::skillUse(const MWWorld::Ptr& actor, ESM::RefId skillId, int useType, float scale)
    {
        mEngineEvents.addToQueue(EngineEvents::OnSkillUse{ getId(actor), skillId.serializeText(), useType, scale });
    }

    void LuaManager::skillLevelUp(const MWWorld::Ptr& actor, ESM::RefId skillId, std::string_view source)
    {
        mEngineEvents.addToQueue(
            EngineEvents::OnSkillLevelUp{ getId(actor), skillId.serializeText(), std::string(source) });
    }

    void LuaManager::jailTimeServed(const MWWorld::Ptr& actor, int days)
    {
        // tes3mp change (minor): pass on the server's ignoreJailSkillIncreases for the local player
        const bool ignoreSkillIncreases = mwmp::Main::isInitialized() && actor == mPlayer
            && mwmp::Main::get().getLocalPlayer()->ignoreJailSkillIncreases;
        mEngineEvents.addToQueue(EngineEvents::OnJailTimeServed{ getId(actor), days, ignoreSkillIncreases });
    }

    void LuaManager::onHit(const MWWorld::Ptr& attacker, const MWWorld::Ptr& victim, const MWWorld::Ptr& weapon,
        const MWWorld::Ptr& ammo, int attackType, float attackStrength, float attackWindUp, float damage, bool isHealth,
        const osg::Vec3f& hitPos, bool successful, MWMechanics::DamageSourceType sourceType)
    {
        /*
            Start of tes3mp addition

            OpenMW 0.50+ applies hits in Lua, so record the attacker of the LocalPlayer or a LocalActor here: it becomes
            their killer if the hit kills them
        */
        if (mwmp::Main::isInitialized() && successful && !attacker.isEmpty() && attacker != victim)
        {
            if (victim == mPlayer)
            {
                mwmp::Main::get().getLocalPlayer()->killer = MechanicsHelper::getTarget(attacker);
                mwmp::Main::get().getLocalPlayer()->killerTime = std::time(nullptr);
            }
            else if (mwmp::Main::get().getCellController()->isLocalActor(victim))
                mwmp::Main::get().getCellController()->getLocalActor(victim)->killer = MechanicsHelper::getTarget(attacker);
        }
        /*
            End of tes3mp addition
        */

        mLua.protectedCall([&](LuaUtil::LuaView& view) {
            sol::table damageTable = view.newTable();
            if (isHealth)
                damageTable["health"] = damage;
            else
                damageTable["fatigue"] = damage;

            sol::table data = view.newTable();
            if (!attacker.isEmpty())
                data["attacker"] = LObject(attacker);
            if (!weapon.isEmpty())
                data["weapon"] = LObject(weapon);
            if (!ammo.isEmpty())
                data["ammo"] = ammo.getCellRef().getRefId().serializeText();
            data["type"] = attackType;
            data["strength"] = attackStrength;
            data["windUp"] = attackWindUp;
            data["damage"] = damageTable;
            data["hitPos"] = hitPos;
            data["successful"] = successful;
            switch (sourceType)
            {
                case MWMechanics::DamageSourceType::Unspecified:
                    data["sourceType"] = "unspecified";
                    break;
                case MWMechanics::DamageSourceType::Melee:
                    data["sourceType"] = "melee";
                    break;
                case MWMechanics::DamageSourceType::Ranged:
                    data["sourceType"] = "ranged";
                    break;
                case MWMechanics::DamageSourceType::Magical:
                    data["sourceType"] = "magic";
                    break;
            }

            sendLocalEvent(victim, "Hit", data);
        });
    }

    void LuaManager::objectAddedToScene(const MWWorld::Ptr& ptr)
    {
        mObjectLists.objectAddedToScene(ptr); // assigns generated RefNum if it is not set yet.
        mEngineEvents.addToQueue(EngineEvents::OnActive{ getId(ptr) });

        LocalScripts* localScripts = ptr.getRefData().getLuaScripts();
        // tes3mp addition: another player's character here is a stand-in. Their own client runs their scripts;
        // NPC scripts on the stand-in would treat it as a player and fail, or act on it twice.
        const bool mpOtherPlayer = mwmp::LuaSync::isEnabled() && mwmp::PlayerList::isDedicatedPlayer(ptr);
        if (!localScripts && !mpOtherPlayer)
        {
            LuaUtil::ScriptIdsWithInitializationData autoStartConf
                = mConfiguration.getLocalConf(getLiveCellRefType(ptr.mRef), ptr.getCellRef().getRefId(), getId(ptr));
            if (!autoStartConf.empty())
            {
                localScripts = createLocalScripts(ptr, std::move(autoStartConf));
                mQueuedAutoStartedScripts.push_back(localScripts->getWeakPointer());
            }
        }
        if (localScripts)
            insertActive(mActiveLocalScripts, localScripts->getWeakPointer());
    }

    void LuaManager::objectRemovedFromScene(const MWWorld::Ptr& ptr)
    {
        /*
            Start of tes3mp addition

            Send the state of the local scripts of objects this client simulates when they leave the scene, so the
            server can give it to the next client that simulates them
        */
        if (mwmp::LuaSync::isEnabled() && ptr != mPlayer && ptr.isInCell() && ptr.getRefData().getLuaScripts() != nullptr
            && !mMpSuspendedLocalScripts.contains(ptr.getRefData().getLuaScripts()) && !ptr.mRef->isDeleted())
        {
            mwmp::LuaSync::get().onLocalScriptsSaved(ptr, mpSaveLocalScripts(ptr));
        }
        /*
            End of tes3mp addition
        */

        mObjectLists.objectRemovedFromScene(ptr);
        LocalScripts* localScripts = ptr.getRefData().getLuaScripts();
        if (localScripts)
        {
            const auto it = findActive(mActiveLocalScripts, localScripts);
            if (it != mActiveLocalScripts.end() && *(*it) == localScripts)
                mActiveLocalScripts.erase(it);
            if (!MWBase::Environment::get().getWorldModel()->getPtr(getId(ptr)).isEmpty())
                mEngineEvents.addToQueue(EngineEvents::OnInactive{ getId(ptr) });
        }
    }

    void LuaManager::inputEvent(const InputEvent& event)
    {
        if (!MyGUI::InputManager::getInstance().isModalAny()
            && !MWBase::Environment::get().getWindowManager()->isConsoleMode())
        {
            mInputEvents.push_back(event);
        }
        mMenuInputEvents.push_back(event);
    }

    MWBase::LuaManager::ActorControls* LuaManager::getActorControls(const MWWorld::Ptr& ptr) const
    {
        LocalScripts* localScripts = ptr.getRefData().getLuaScripts();
        if (!localScripts)
            return nullptr;
        return localScripts->getActorControls();
    }

    void LuaManager::addCustomLocalScript(const MWWorld::Ptr& ptr, int scriptId, std::string_view initData)
    {
        LocalScripts* localScripts = ptr.getRefData().getLuaScripts();
        if (!localScripts)
        {
            localScripts = createLocalScripts(ptr);
            localScripts->addAutoStartedScripts();
            if (ptr.isInCell() && MWBase::Environment::get().getWorldScene()->isCellActive(*ptr.getCell()))
            {
                localScripts->setActive(true, false);
                insertActive(mActiveLocalScripts, localScripts->getWeakPointer());
            }
        }
        localScripts->addCustomScript(scriptId, initData);
    }

    LocalScripts* LuaManager::createLocalScripts(
        const MWWorld::Ptr& ptr, std::optional<LuaUtil::ScriptIdsWithInitializationData> autoStartConf)
    {
        assert(mInitialized);
        std::shared_ptr<LocalScripts> scripts;
        const uint32_t type = getLiveCellRefType(ptr.mRef);
        if (type == ESM::REC_STAT)
            throw std::runtime_error("Lua scripts on static objects are not allowed");
        else if (type == ESM::REC_INTERNAL_PLAYER)
        {
            scripts = std::make_shared<PlayerScripts>(&mLua, LObject(getId(ptr)));
            scripts->setAutoStartConf(mConfiguration.getPlayerConf());
            for (const auto& [name, package] : mPlayerPackages)
                scripts->addPackage(name, package);
        }
        else
        {
            scripts = std::make_shared<LocalScripts>(&mLua, LObject(getId(ptr)), &mScriptTracker);
            if (!autoStartConf.has_value())
                autoStartConf = mConfiguration.getLocalConf(type, ptr.getCellRef().getRefId(), getId(ptr));
            scripts->setAutoStartConf(std::move(*autoStartConf));
            for (const auto& [name, package] : mLocalPackages)
                scripts->addPackage(name, package);
        }
        scripts->setSerializer(mLocalSerializer.get());

        /*
            tes3mp addition: scripts containers start their auto-start scripts as soon as anything touches them (an
            event, becoming active). In multiplayer, mods' scripts on the player, and on every object until the global
            scripts have started, wait for mpLoadPlayerScripts or mpStartDeferredLocalScripts
        */
        if (mwmp::LuaSync::isEnabled() && (type == ESM::REC_INTERNAL_PLAYER || !mGlobalScriptsStarted))
            scripts->mpSetAutoStartFilter([this](int id) { return mpIsEngineScript(id); });

        MWWorld::RefData& refData = ptr.getRefData();
        refData.setLuaScripts(std::move(scripts));
        return refData.getLuaScripts();
    }

    void LuaManager::write(ESM::ESMWriter& writer, Loading::Listener& progress)
    {
        writer.startRecord(ESM::REC_LUAM);

        writer.writeHNT<double>("LUAW", MWBase::Environment::get().getWorld()->getTimeManager()->getSimulationTime());
        writer.writeFormId(MWBase::Environment::get().getWorldModel()->getLastGeneratedRefNum(), true);
        mConfiguration.write(writer);
        ESM::LuaScripts globalScripts;
        mGlobalScripts.save(globalScripts);
        globalScripts.save(writer);
        mLuaEvents.save(writer);

        writer.endRecord(ESM::REC_LUAM);
    }

    void LuaManager::readRecord(ESM::ESMReader& reader, uint32_t type)
    {
        if (type != ESM::REC_LUAM)
            throw std::runtime_error("ESM::REC_LUAM is expected");

        double simulationTime;
        reader.getHNT(simulationTime, "LUAW");
        MWBase::Environment::get().getWorld()->getTimeManager()->setSimulationTime(simulationTime);
        ESM::FormId lastGenerated = reader.getFormId(true);
        if (lastGenerated.hasContentFile())
            throw std::runtime_error("Last generated RefNum is invalid");
        MWBase::Environment::get().getWorldModel()->setLastGeneratedRefNum(lastGenerated);

        mConfiguration.read(reader);

        // TODO: don't execute scripts right away, it will be necessary in multiplayer where global storage requires
        // initialization. For now just set global storage as active slightly before it would be set by gameLoaded()
        mGlobalStorage.setActive(true);

        ESM::LuaScripts globalScripts;
        globalScripts.load(reader);
        mLua.protectedCall([&](LuaUtil::LuaView& view) {
            mLuaEvents.load(view.sol(), reader, mContentFileMapping, mGlobalLoader.get());
        });

        mGlobalScripts.setSavedDataDeserializer(mGlobalLoader.get());
        mGlobalScripts.load(globalScripts);
        mGlobalScriptsStarted = true;
    }

    void LuaManager::saveLocalScripts(const MWWorld::Ptr& ptr, ESM::LuaScripts& data)
    {
        if (ptr.getRefData().getLuaScripts())
            ptr.getRefData().getLuaScripts()->save(data);
        else
            data.mScripts.clear();
    }

    void LuaManager::loadLocalScripts(const MWWorld::Ptr& ptr, const ESM::LuaScripts& data)
    {
        if (data.mScripts.empty())
        {
            if (ptr.getRefData().getLuaScripts())
                ptr.getRefData().setLuaScripts(nullptr);
            return;
        }

        MWBase::Environment::get().getWorldModel()->registerPtr(ptr);
        LocalScripts* scripts = createLocalScripts(ptr);

        scripts->setSerializer(mLocalSerializer.get());
        scripts->setSavedDataDeserializer(mLocalLoader.get());
        scripts->load(data);
    }

    void LuaManager::reloadAllScriptsImpl()
    {
        Log(Debug::Info) << "Reload Lua";

        LuaUi::clearGameInterface();
        LuaUi::clearMenuInterface();
        LuaUi::clearSettings();
        MWBase::Environment::get().getWindowManager()->setConsoleMode("");
        MWBase::Environment::get().getL10nManager()->dropCache();
        for (const std::string& name : mUiResourceManager.cursorNames())
            MWBase::Environment::get().getWindowManager()->removeLuaCursor(name);
        mUiResourceManager.clear();
        mLua.dropScriptCache();
        mInputActions.clear(true);
        mInputTriggers.clear(true);

        ESM::LuaScripts globalData;

        if (mGlobalScriptsStarted)
        {
            mGlobalScripts.setSavedDataDeserializer(mGlobalSerializer.get());
            mGlobalScripts.save(globalData);
            mGlobalStorage.clearTemporaryAndRemoveCallbacks();
        }

        std::unordered_map<ESM::RefNum, ESM::LuaScripts> localData;

        for (const auto& [id, ptr] : MWBase::Environment::get().getWorldModel()->getPtrRegistryView())
        {
            LocalScripts* scripts = ptr.getRefData().getLuaScripts();
            if (scripts == nullptr)
                continue;
            scripts->setSavedDataDeserializer(mLocalSerializer.get());
            ESM::LuaScripts data;
            scripts->save(data);
            localData[id] = std::move(data);
        }

        initConfiguration(true);

        mMenuScripts.removeAllScripts();

        mPlayerStorage.clearTemporaryAndRemoveCallbacks();

        mMenuScripts.addAutoStartedScripts();

        for (const auto& [id, ptr] : MWBase::Environment::get().getWorldModel()->getPtrRegistryView())
        {
            LocalScripts* scripts = ptr.getRefData().getLuaScripts();
            if (scripts == nullptr)
                continue;
            scripts->load(localData[id]);
        }

        for (const LuaUtil::ScriptsContainerWeakPtr& ptr : mActiveLocalScripts)
        {
            if (LocalScripts* scripts = asLocal(ptr))
                scripts->setActive(true);
        }

        if (mGlobalScriptsStarted)
        {
            mGlobalScripts.load(globalData);
        }
    }

    void LuaManager::handleConsoleCommand(
        const std::string& consoleMode, const std::string& command, const MWWorld::Ptr& selectedPtr)
    {
        PlayerScripts* playerScripts = nullptr;
        if (!mPlayer.isEmpty())
            playerScripts = dynamic_cast<PlayerScripts*>(mPlayer.getRefData().getLuaScripts());
        bool processed = mMenuScripts.consoleCommand(consoleMode, command);
        if (playerScripts)
        {
            sol::object selected = sol::nil;
            if (!selectedPtr.isEmpty())
                mLua.protectedCall([&](LuaUtil::LuaView& view) {
                    selected = sol::make_object(view.sol(), LObject(getId(selectedPtr)));
                });
            if (playerScripts->consoleCommand(consoleMode, command, selected))
                processed = true;
        }
        if (!processed)
            MWBase::Environment::get().getWindowManager()->printToConsole(
                "No Lua handlers for console\n", MWBase::WindowManager::sConsoleColor_Error);
    }

    LuaManager::DelayedAction::DelayedAction(LuaUtil::LuaState* state, std::function<void()> fn, std::string_view name)
        : mFn(std::move(fn))
        , mName(name)
    {
        if (Settings::lua().mLuaDebug)
            mCallerTraceback = state->debugTraceback();
    }

    void LuaManager::DelayedAction::apply() const
    {
        try
        {
            mFn();
        }
        catch (const std::exception& e)
        {
            Log(Debug::Error) << "Error in DelayedAction " << mName << ": " << e.what();

            if (mCallerTraceback.empty())
                Log(Debug::Error) << "Set 'lua debug=true' in settings.cfg to enable action tracebacks";
            else
                Log(Debug::Error) << "Caller " << mCallerTraceback;
        }
    }

    void LuaManager::addAction(std::function<void()> action, std::string_view name)
    {
        if (mApplyingDelayedActions && !mRunningTeleportHandlers)
            throw std::runtime_error("DelayedAction is not allowed to create another DelayedAction");
        mActionQueue.emplace_back(&mLua, std::move(action), name);
    }

    void LuaManager::addTeleportPlayerAction(std::function<void()> action)
    {
        mTeleportPlayerAction = DelayedAction(&mLua, std::move(action), "TeleportPlayer");
    }

    void LuaManager::reportStats(unsigned int frameNumber, Misc::FrameStats& stats) const
    {
        stats.setAttribute(frameNumber, "Lua UsedMemory", static_cast<double>(mLua.getTotalMemoryUsage()));
    }

    std::string LuaManager::formatResourceUsageStats() const
    {
        if (!LuaUtil::LuaState::isProfilerEnabled())
            return "Lua profiler is disabled";

        std::stringstream out;

        constexpr unsigned nameW = 50;
        constexpr int valueW = 12;

        auto outMemSize = [&](size_t bytes) {
            constexpr size_t limit = 10000;
            out << std::right << std::setw(valueW - 3);
            if (bytes < limit)
                out << bytes << " B ";
            else if (bytes < limit * 1024)
                out << (bytes / 1024) << " KB";
            else if (bytes < limit * 1024 * 1024)
                out << (bytes / (1024 * 1024)) << " MB";
            else
                out << (bytes / (1024 * 1024 * 1024)) << " GB";
        };

        const uint64_t smallAllocSize = Settings::lua().mSmallAllocMaxSize;
        out << "Total memory usage:";
        outMemSize(mLua.getTotalMemoryUsage());
        out << "\n";
        out << "LuaUtil::ScriptsContainer count: " << LuaUtil::ScriptsContainer::getInstanceCount() << "\n";
        out << "\n";
        out << "small alloc max size = " << smallAllocSize << " (section [Lua] in settings.cfg)\n";
        out << "Smaller values give more information for the profiler, but increase performance overhead.\n";
        out << "  Memory allocations <= " << smallAllocSize << " bytes:";
        outMemSize(mLua.getSmallAllocMemoryUsage());
        out << " (not tracked)\n";
        out << "  Memory allocations >  " << smallAllocSize << " bytes:";
        outMemSize(mLua.getTotalMemoryUsage() - mLua.getSmallAllocMemoryUsage());
        out << " (see the table below)\n\n";

        using Stats = LuaUtil::ScriptsContainer::ScriptStats;

        std::vector<Stats> activeStats;
        mGlobalScripts.collectStats(activeStats);
        for (const LuaUtil::ScriptsContainerWeakPtr& ptr : mActiveLocalScripts)
        {
            if (LocalScripts* scripts = asLocal(ptr))
                scripts->collectStats(activeStats);
        }

        std::vector<Stats> selectedStats;
        MWWorld::Ptr selectedPtr = MWBase::Environment::get().getWindowManager()->getConsoleSelectedObject();
        LocalScripts* selectedScripts = nullptr;
        if (!selectedPtr.isEmpty())
        {
            selectedScripts = selectedPtr.getRefData().getLuaScripts();
            if (selectedScripts)
                selectedScripts->collectStats(selectedStats);
            out << "Profiled object (selected in the in-game console): " << selectedPtr.toString() << "\n";
        }
        else
            out << "No selected object. Use the in-game console to select an object for detailed profile.\n";
        out << "\n";

        out << "Legend\n";
        out << "  ops:        Averaged number of Lua instruction per frame;\n";
        out << "  memory:     Aggregated size of Lua allocations > " << smallAllocSize << " bytes;\n";
        out << "  [all]:      Sum over all instances of each script;\n";
        out << "  [active]:   Sum over all active (i.e. currently in scene) instances of each script;\n";
        out << "  [inactive]: Sum over all inactive instances of each script;\n";
        out << "  [for selected object]: Only for the object that is selected in the console;\n";
        out << "\n";

        out << std::left;
        out << " " << std::setw(nameW + 2) << "*** Resource usage per script";
        out << std::right;
        out << std::setw(valueW) << "ops";
        out << std::setw(valueW) << "memory";
        out << std::setw(valueW) << "memory";
        out << std::setw(valueW) << "ops";
        out << std::setw(valueW) << "memory";
        out << "\n";
        out << std::left << " " << std::setw(nameW + 2) << "[name]" << std::right;
        out << std::setw(valueW) << "[all]";
        out << std::setw(valueW) << "[active]";
        out << std::setw(valueW) << "[inactive]";
        out << std::setw(valueW * 2) << "[for selected object]";
        out << "\n";

        for (size_t i = 0; i < mConfiguration.size(); ++i)
        {
            bool isGlobal = mConfiguration[i].mFlags & ESM::LuaScriptCfg::sGlobal;
            bool isMenu = mConfiguration[i].mFlags & ESM::LuaScriptCfg::sMenu;

            out << std::left;
            out << " " << std::setw(nameW) << mConfiguration[i].mScriptPath.value();
            if (mConfiguration[i].mScriptPath.value().size() > nameW)
                out << "\n " << std::setw(nameW) << ""; // if path is too long, break line
            out << std::right;
            out << std::setw(valueW) << static_cast<int64_t>(activeStats[i].mAvgInstructionCount);
            outMemSize(static_cast<size_t>(activeStats[i].mMemoryUsage));
            outMemSize(mLua.getMemoryUsageByScriptIndex(static_cast<unsigned>(i))
                - static_cast<uint64_t>(activeStats[i].mMemoryUsage));

            if (isGlobal)
                out << std::setw(valueW * 2) << "NA (global script)";
            else if (isMenu && (!selectedScripts || !selectedScripts->hasScript(static_cast<int>(i))))
                out << std::setw(valueW * 2) << "NA (menu script)";
            else if (selectedPtr.isEmpty())
                out << std::setw(valueW * 2) << "NA (not selected) ";
            else if (!selectedScripts || !selectedScripts->hasScript(static_cast<int>(i)))
                out << std::setw(valueW * 2) << "NA";
            else
            {
                out << std::setw(valueW) << static_cast<int64_t>(selectedStats[i].mAvgInstructionCount);
                outMemSize(static_cast<size_t>(selectedStats[i].mMemoryUsage));
            }
            out << "\n";
        }

        return out.str();
    }

    /*
        Start of tes3mp addition

        OpenMW Lua synchronization, see docs/tes3mp/lua-multiplayer.md
    */
    LuaUtil::ScriptIdsWithInitializationData LuaManager::mpGlobalConf(bool authority) const
    {
        LuaUtil::ScriptIdsWithInitializationData conf = mConfiguration.getGlobalConf();
        if (!authority)
        {
            const mwmp::LuaSync& sync = mwmp::LuaSync::get();
            std::erase_if(conf, [&](const auto& entry) {
                return sync.getGlobalScriptMode(mConfiguration[entry.first].mScriptPath.value())
                    == mwmp::LuaSync::Mode::Authority;
            });
        }
        return conf;
    }

    bool LuaManager::mpStartGlobalScripts(
        bool authority, const std::string* authorityState, const std::string* clientState)
    {
        // A new game is a new world for authority mode scripts (the server has no state of them yet) and a new
        // character for this player's client mode scripts (the server has no state of them for this player yet)
        const bool newWorld = authority && authorityState != nullptr && authorityState->empty();
        const bool newCharacter = !mGlobalScriptsStarted && clientState != nullptr && clientState->empty();

        const mwmp::LuaSync& sync = mwmp::LuaSync::get();
        auto isAuthorityMode = [&](int scriptId) {
            return sync.getGlobalScriptMode(mConfiguration[scriptId].mScriptPath.value())
                == mwmp::LuaSync::Mode::Authority;
        };

        // Client mode scripts keep their state when they are restarted because the authority changed
        ESM::LuaScripts saved;
        if (mGlobalScriptsStarted)
        {
            mGlobalScripts.save(saved);
            std::erase_if(
                saved.mScripts, [&](const ESM::LuaScript& script) { return isAuthorityMode(script.mScriptId); });
        }

        // The player's client mode scripts, with the state the server kept (sent once, at login)
        if (clientState != nullptr && !clientState->empty())
        {
            ESM::LuaScripts clientScripts = mpDecodeScripts(*clientState, "client mode global");
            for (ESM::LuaScript& script : clientScripts.mScripts)
            {
                if (isAuthorityMode(script.mScriptId) || mpIsEngineScript(script.mScriptId))
                    continue;
                std::erase_if(saved.mScripts, [&](const ESM::LuaScript& s) { return s.mScriptId == script.mScriptId; });
                saved.mScripts.push_back(std::move(script));
            }
        }

        if (authority && authorityState != nullptr && !authorityState->empty())
        {
            ESM::LuaScripts authorityScripts = mpDecodeScripts(*authorityState, "authority mode global");
            for (ESM::LuaScript& script : authorityScripts.mScripts)
            {
                if (!isAuthorityMode(script.mScriptId))
                {
                    Log(Debug::Warning) << "Ignoring saved state of global script "
                                        << mConfiguration[script.mScriptId].mScriptPath
                                        << ", which is not an authority mode script on this client";
                    continue;
                }
                saved.mScripts.push_back(std::move(script));
            }
        }

        mGlobalStorage.setActive(true);
        if (mGlobalScriptsStarted)
            mGlobalStorage.clearTemporaryValues();
        mGlobalScripts.setAutoStartConf(mpGlobalConf(authority));
        mGlobalScripts.setSavedDataDeserializer(mGlobalSerializer.get());
        if (saved.mScripts.empty())
        {
            mGlobalScripts.removeAllScripts();
            mGlobalScripts.addAutoStartedScripts();
        }
        else
        {
            mGlobalScripts.load(saved);
            // Start them now, so that the settings and storage they set up are there for the local scripts below
            mGlobalScripts.mpEnsureLoaded();
        }

        Log(Debug::Info) << "Started global Lua scripts as " << (authority ? "the Lua world authority" : "a client");

        /*
            Every client starts a new game when it joins, so onNewGame can't follow that. It runs once per world for
            authority mode scripts, on the authority, and once per character for client mode scripts, on that
            player's client. A world or character the server has state of is never new again.
        */
        if (newWorld || newCharacter)
        {
            mGlobalScripts.mpNewGameStarted([&](int scriptId) {
                return isAuthorityMode(scriptId) ? newWorld : newCharacter;
            });
            Log(Debug::Info) << "Ran onNewGame of global Lua scripts for a new "
                             << (newWorld && newCharacter ? "world and character" : newWorld ? "world" : "character");
        }
        mGlobalScriptsStarted = true;
        mpStartDeferredLocalScripts();
        if (mMpDeferredPlayerScripts)
        {
            const std::string playerData = std::move(*mMpDeferredPlayerScripts);
            mMpDeferredPlayerScripts.reset();
            mpLoadPlayerScripts(playerData);
        }
        return newWorld;
    }

    std::string LuaManager::mpSaveAuthorityScripts()
    {
        const mwmp::LuaSync& sync = mwmp::LuaSync::get();
        ESM::LuaScripts saved;
        mGlobalScripts.save(saved);
        std::erase_if(saved.mScripts, [&](const ESM::LuaScript& script) {
            return sync.getGlobalScriptMode(mConfiguration[script.mScriptId].mScriptPath.value())
                != mwmp::LuaSync::Mode::Authority;
        });
        return mpEncodeScripts(saved);
    }

    std::vector<std::string> LuaManager::mpAuthorityHandledEvents()
    {
        const mwmp::LuaSync& sync = mwmp::LuaSync::get();
        return mGlobalScripts.mpHandledEvents([&](int scriptId) {
            return sync.getGlobalScriptMode(mConfiguration[scriptId].mScriptPath.value())
                == mwmp::LuaSync::Mode::Authority;
        });
    }

    std::string LuaManager::mpEncodeScripts(const ESM::LuaScripts& saved) const
    {
        const mwmp::LuaSync& sync = mwmp::LuaSync::get();
        uint32_t count = 0;
        std::string body;
        for (const ESM::LuaScript& script : saved.mScripts)
        {
            const std::string_view path = mConfiguration[script.mScriptId].mScriptPath.value();
            try
            {
                std::string entry;
                mpWriteString(entry, path);
                mpWriteString(entry, sync.dataToNetwork(script.mData));
                mpWriteValue<uint32_t>(entry, static_cast<uint32_t>(script.mTimers.size()));
                for (const ESM::LuaTimer& timer : script.mTimers)
                {
                    mpWriteValue<uint8_t>(entry, static_cast<uint8_t>(timer.mType));
                    mpWriteValue<double>(entry, timer.mTime);
                    mpWriteString(entry, timer.mCallbackName);
                    mpWriteString(entry, sync.dataToNetwork(timer.mCallbackArgument));
                }
                body += entry;
                ++count;
            }
            catch (const std::exception& e)
            {
                Log(Debug::Error) << "Can not save the state of Lua script " << path << ": " << e.what();
            }
        }

        std::string out;
        mpWriteValue<uint32_t>(out, count);
        out += body;
        return out;
    }

    ESM::LuaScripts LuaManager::mpDecodeScripts(std::string_view data, std::string_view what) const
    {
        const mwmp::LuaSync& sync = mwmp::LuaSync::get();
        ESM::LuaScripts result;
        if (data.empty())
            return result;
        try
        {
            MpReader reader{ data };
            const uint32_t count = reader.value<uint32_t>();
            for (uint32_t i = 0; i < count; ++i)
            {
                const std::string path = reader.string();
                ESM::LuaScript script;
                script.mData = sync.dataToLocal(reader.string());
                const uint32_t timerCount = reader.value<uint32_t>();
                for (uint32_t t = 0; t < timerCount; ++t)
                {
                    ESM::LuaTimer timer;
                    timer.mType = static_cast<ESM::LuaTimer::Type>(reader.value<uint8_t>() != 0);
                    timer.mTime = reader.value<double>();
                    timer.mCallbackName = reader.string();
                    timer.mCallbackArgument = sync.dataToLocal(reader.string());
                    script.mTimers.push_back(std::move(timer));
                }

                const std::optional<int> scriptId = mConfiguration.findId(VFS::Path::Normalized(path));
                if (!scriptId)
                {
                    Log(Debug::Warning) << "Ignoring saved state of " << what << " Lua script " << path
                                        << ", which isn't installed on this client";
                    continue;
                }
                script.mScriptId = *scriptId;
                result.mScripts.push_back(std::move(script));
            }
        }
        catch (const std::exception& e)
        {
            Log(Debug::Error) << "Can not load the state of " << what << " Lua scripts: " << e.what();
        }
        return result;
    }

    void LuaManager::mpRemoveEngineScripts(ESM::LuaScripts& saved) const
    {
        // OpenMW's own scripts (camera, controls, UI, AI, combat) keep the state of the current session: the engine
        // state they mirror isn't persisted by multiplayer servers. Only mods' script state is
        std::erase_if(saved.mScripts, [&](const ESM::LuaScript& script) { return mpIsEngineScript(script.mScriptId); });
    }

    std::string LuaManager::mpSavePlayerScripts()
    {
        if (mPlayer.isEmpty() || mPlayer.getRefData().getLuaScripts() == nullptr)
            return {};
        ESM::LuaScripts saved;
        mPlayer.getRefData().getLuaScripts()->save(saved);
        mpRemoveEngineScripts(saved);
        return mpEncodeScripts(saved);
    }

    void LuaManager::mpLoadPlayerScripts(std::string_view data)
    {
        LocalScripts* scripts = mPlayer.isEmpty() ? nullptr : mPlayer.getRefData().getLuaScripts();
        if (scripts == nullptr)
            return;
        // Before the global scripts: mods' player scripts read the settings and interfaces their global scripts set
        // up, and the player isn't in a cell yet. They start right after the global scripts (mpStartGlobalScripts)
        if (!mGlobalScriptsStarted)
        {
            mMpDeferredPlayerScripts = std::string(data);
            Log(Debug::Info) << "The player's mod Lua scripts wait for the global scripts";
            return;
        }
        ESM::LuaScripts saved = mpDecodeScripts(data, "player");
        mpRemoveEngineScripts(saved);
        // The player's mod scripts start now, each once: restarting a running script would run its top-level code
        // again, and mods register settings groups and input triggers there
        scripts->mpSetAutoStartFilter({});
        scripts->mpStartScripts([this](int id) { return !mpIsEngineScript(id); }, saved);
        Log(Debug::Info) << "Started the player's mod Lua scripts, " << std::dec << saved.mScripts.size()
                         << " of them with their saved state";
    }

    std::string LuaManager::mpSaveClientGlobalScripts()
    {
        if (!mGlobalScriptsStarted)
            return {};
        const mwmp::LuaSync& sync = mwmp::LuaSync::get();
        ESM::LuaScripts saved;
        mGlobalScripts.save(saved);
        std::erase_if(saved.mScripts, [&](const ESM::LuaScript& script) {
            return mpIsEngineScript(script.mScriptId)
                || sync.getGlobalScriptMode(mConfiguration[script.mScriptId].mScriptPath.value())
                == mwmp::LuaSync::Mode::Authority;
        });
        return mpEncodeScripts(saved);
    }

    bool LuaManager::mpIsEngineScript(int scriptId) const
    {
        return Misc::StringUtils::ciStartsWith(mConfiguration[scriptId].mScriptPath.value(), "scripts/omw/");
    }

    std::string LuaManager::mpSaveLocalScripts(const MWWorld::Ptr& ptr)
    {
        LocalScripts* scripts = ptr.getRefData().getLuaScripts();
        if (scripts == nullptr)
            return {};
        ESM::LuaScripts saved;
        scripts->save(saved);
        mpRemoveEngineScripts(saved);
        return mpEncodeScripts(saved);
    }

    void LuaManager::mpStartDeferredLocalScripts()
    {
        const LocalScripts* player = mPlayer.isEmpty() ? nullptr : mPlayer.getRefData().getLuaScripts();
        std::size_t started = 0;
        for (const LuaUtil::ScriptsContainerWeakPtr& weak : mMpDeferredLocalScripts)
        {
            LocalScripts* scripts = asLocal(weak);
            if (scripts == nullptr || scripts == player)
                continue;
            ESM::LuaScripts saved;
            if (auto it = mMpDeferredLocalState.find(scripts); it != mMpDeferredLocalState.end())
                saved = std::move(it->second);
            scripts->mpSetAutoStartFilter({});
            scripts->mpStartScripts([this](int id) { return !mpIsEngineScript(id); }, saved);
            ++started;
        }
        mMpDeferredLocalScripts.clear();
        mMpDeferredLocalState.clear();

        // Scripts that global scripts had added at runtime, from the state the server sent
        std::vector<std::pair<ESM::RefNum, ESM::LuaScripts>> runtime;
        runtime.swap(mMpDeferredRuntimeScripts);
        for (auto& [refNum, saved] : runtime)
        {
            const MWWorld::Ptr ptr = MWBase::Environment::get().getWorldModel()->getPtr(refNum);
            if (ptr.isEmpty() || ptr.mRef->isDeleted())
                continue;
            if (LocalScripts* scripts = ptr.getRefData().getLuaScripts())
                scripts->restoreScripts(saved);
            else
            {
                loadLocalScripts(ptr, saved);
                LocalScripts* created = ptr.getRefData().getLuaScripts();
                // A disabled object isn't in the scene: its scripts become active when it's enabled
                if (created != nullptr && ptr.isInCell() && ptr.getRefData().isEnabled()
                    && MWBase::Environment::get().getWorldScene()->isCellActive(*ptr.getCell()))
                {
                    created->setActive(true, false);
                    insertActive(mActiveLocalScripts, created->getWeakPointer());
                }
            }
            ++started;
        }

        if (started > 0)
            Log(Debug::Info) << "Started the mod Lua scripts of " << started
                             << " objects that were waiting for the global scripts";
    }

    void LuaManager::mpLoadLocalScripts(const MWWorld::Ptr& ptr, std::string_view data)
    {
        ESM::LuaScripts saved = mpDecodeScripts(data, "local");
        mpRemoveEngineScripts(saved);
        if (saved.mScripts.empty() || ptr == mPlayer)
            return;

        if (LocalScripts* scripts = ptr.getRefData().getLuaScripts())
        {
            // Its mod scripts haven't started yet: they start with this state after the global scripts
            const bool deferred = std::any_of(mMpDeferredLocalScripts.begin(), mMpDeferredLocalScripts.end(),
                [&](const LuaUtil::ScriptsContainerWeakPtr& weak) { return asLocal(weak) == scripts; });
            if (deferred)
                mMpDeferredLocalState[scripts] = std::move(saved);
            else if (!mGlobalScriptsStarted)
            {
                // Its auto-started scripts are still queued: the next update defers them, and they start with this
                mMpDeferredLocalState[scripts] = std::move(saved);
            }
            else
                scripts->restoreScripts(saved);
            return;
        }

        // Before the global scripts: scripts that global scripts added at runtime read their settings and interfaces
        if (!mGlobalScriptsStarted)
        {
            const ESM::RefNum refNum = ptr.getCellRef().getRefNum();
            if (refNum.isSet())
            {
                std::erase_if(mMpDeferredRuntimeScripts, [&](const auto& entry) { return entry.first == refNum; });
                mMpDeferredRuntimeScripts.emplace_back(refNum, std::move(saved));
            }
            return;
        }

        // Scripts that were added to this object at runtime: create its container like a saved game would
        loadLocalScripts(ptr, saved);
        LocalScripts* scripts = ptr.getRefData().getLuaScripts();
        // A disabled object isn't in the scene: its scripts become active when it's enabled
        if (scripts != nullptr && ptr.isInCell() && ptr.getRefData().isEnabled()
            && MWBase::Environment::get().getWorldScene()->isCellActive(*ptr.getCell()))
        {
            scripts->setActive(true, false);
            insertActive(mActiveLocalScripts, scripts->getWeakPointer());
        }
    }

    void LuaManager::mpForEachSimulatedLocalScripts(const std::function<void(const MWWorld::Ptr&)>& callback)
    {
        for (const LuaUtil::ScriptsContainerWeakPtr& weak : mActiveLocalScripts)
        {
            LocalScripts* scripts = asLocal(weak);
            if (scripts == nullptr || mMpSuspendedLocalScripts.contains(scripts))
                continue;
            const MWWorld::Ptr ptr = scripts->getPtrOrEmpty();
            if (!ptr.isEmpty() && ptr != mPlayer && ptr.isInCell())
                callback(ptr);
        }
    }

    void LuaManager::mpDeliverGlobalEvent(std::string name, std::string data, bool authorityOnly)
    {
        LuaEvents::Global event{ std::move(name), std::move(data) };
        event.mFromNetwork = true;
        event.mAuthorityOnly = authorityOnly;
        mLuaEvents.addGlobalEvent(std::move(event));
    }

    void LuaManager::mpDeliverLocalEvent(ESM::RefNum target, std::string name, std::string data)
    {
        LuaEvents::Local event{ target, std::move(name), std::move(data) };
        event.mFromNetwork = true;
        mLuaEvents.addLocalEvent(std::move(event));
    }

    void LuaManager::mpChangeLocalScript(const MWWorld::Ptr& ptr, bool add, const sol::table& args)
    {
        const std::optional<int> scriptId
            = mConfiguration.findId(VFS::Path::Normalized(args.get<std::string_view>(1)));
        if (!scriptId || !(mConfiguration[*scriptId].mFlags & ESM::LuaScriptCfg::sCustom) || ptr == mPlayer)
            return;
        LocalScripts* scripts = ptr.getRefData().getLuaScripts();
        // A global script that runs on every client has added or removed it here too
        if ((scripts != nullptr && scripts->hasScript(*scriptId)) == add)
            return;
        if (!add)
        {
            if (scripts->getAutoStartConf().count(*scriptId) == 0)
                scripts->removeScript(*scriptId);
            return;
        }
        const sol::object initData = args.get<sol::object>(2);
        if (initData.is<sol::table>())
            addCustomLocalScript(ptr, *scriptId, LuaUtil::serialize(initData, mGlobalSerializer.get()));
        else
            addCustomLocalScript(ptr, *scriptId, mConfiguration[*scriptId].mInitializationData);
    }

    void LuaManager::mpRemoteCall(ESM::RefNum target, const std::string& op, std::string_view data)
    {
        // "Actor.spells:add" -> types.Actor.spells(object):add(...), "NPC.joinFaction" -> types.NPC.joinFaction(object, ...)
        const std::size_t dot = op.find('.');
        if (dot == std::string::npos)
            return;
        const std::size_t colon = op.find(':', dot);
        const std::string typeName = op.substr(0, dot);
        const std::string function = op.substr(dot + 1, colon == std::string::npos ? std::string::npos : colon - dot - 1);
        const std::string method = colon == std::string::npos ? std::string() : op.substr(colon + 1);

        const MWWorld::Ptr ptr = MWBase::Environment::get().getWorldModel()->getPtr(target);
        if (ptr.isEmpty())
            return;

        // Changes to this client's player by a global script on another client, see objectbindings.cpp
        if (typeName == "MP")
        {
            mLua.protectedCall([&](LuaUtil::LuaView& view) {
                try
                {
                    sol::object args = LuaUtil::deserialize(view.sol(), data, mGlobalSerializer.get());
                    if (!args.is<sol::table>())
                        return;
                    // A script that a global script on another client added to or removed from an object
                    if (function == "addScript" || function == "removeScript")
                        mpChangeLocalScript(ptr, function == "addScript", args.as<sol::table>());
                    else
                        mpApplyPlayerCall(*this, ptr, function, args.as<sol::table>());
                }
                catch (const std::exception& e)
                {
                    Log(Debug::Error) << "Lua call " << op << " from another player failed: " << e.what();
                }
            });
            return;
        }

        mLua.protectedCall([&](LuaUtil::LuaView& view) {
            if (!mMpRemoteCall.valid())
            {
                sol::protected_function make = view.sol().load(R"(
                    local types = ...
                    local unpack = table.unpack or unpack
                    return function(typeName, fn, method, object, args)
                        local api = types[typeName]
                        if method == '' then
                            return api[fn](object, unpack(args, 1, args.n))
                        end
                        local store = api[fn](object)
                        return store[method](store, unpack(args, 1, args.n))
                    end
                )", "mpRemoteCall");
                sol::protected_function_result made = make(mMpGlobalTypes);
                if (!made.valid())
                {
                    sol::error error = made;
                    throw std::runtime_error(error.what());
                }
                mMpRemoteCall = made.get<sol::protected_function>();
            }
            sol::object args = LuaUtil::deserialize(view.sol(), data, mGlobalSerializer.get());
            sol::protected_function_result result
                = mMpRemoteCall(typeName, function, method, GObject(ptr), args);
            if (!result.valid())
            {
                sol::error error = result;
                Log(Debug::Error) << "Lua call " << op << " from another player failed: " << error.what();
            }
        });
    }

    void LuaManager::mpSetItemData(ESM::RefNum target, const std::string& property, std::string_view data)
    {
        const MWWorld::Ptr ptr = MWBase::Environment::get().getWorldModel()->getPtr(target);
        if (ptr.isEmpty())
            return;
        // Owners are ids and a rank, as text; empty clears them
        if (property == "owner.recordId")
            ptr.getCellRef().setOwner(data.empty() ? ESM::RefId() : ESM::RefId::deserializeText(data));
        else if (property == "owner.factionId")
            ptr.getCellRef().setFaction(data.empty() ? ESM::RefId() : ESM::RefId::deserializeText(data));
        else if (property == "owner.factionRank")
            ptr.getCellRef().setFactionRank(data.empty() ? 0 : std::stoi(std::string(data)));
        else
            mLua.protectedCall([&](LuaUtil::LuaView& view) {
                mpApplyItemData(ptr, property, LuaUtil::deserialize(view.sol(), data, mGlobalSerializer.get()));
            });
    }

    void LuaManager::mpApplyEffect(ESM::RefNum target, const std::string& op, std::string_view data)
    {
        MWWorld::Ptr ptr;
        if (target.isSet())
        {
            ptr = MWBase::Environment::get().getWorldModel()->getPtr(target);
            if (ptr.isEmpty() || !ptr.isInCell()
                || !MWBase::Environment::get().getWorldScene()->isCellActive(*ptr.getCell()))
                return; // not loaded here
        }
        mLua.protectedCall([&](LuaUtil::LuaView& view) {
            sol::object args = LuaUtil::deserialize(view.sol(), data, mGlobalSerializer.get());
            if (args.is<sol::table>())
                mwmp::LuaEffects::apply(op, ptr, args.as<sol::table>(), data);
        });
    }

    void LuaManager::mpSetStorageValue(std::string_view section, std::string_view key, std::string_view data)
    {
        BoolScopeGuard guard(mMpApplyingStorage);
        mGlobalStorage.setActive(true);
        mLua.protectedCall([&](LuaUtil::LuaView& view) {
            sol::object value = sol::nil;
            if (!data.empty())
                value = LuaUtil::deserialize(view.sol(), data, mGlobalSerializer.get());
            mGlobalStorage.setSingleValue(section, key, value);
        });
    }

    void LuaManager::mpResetStorageSection(std::string_view section, std::string_view data)
    {
        BoolScopeGuard guard(mMpApplyingStorage);
        mGlobalStorage.setActive(true);
        mLua.protectedCall([&](LuaUtil::LuaView& view) {
            sol::optional<sol::table> values;
            if (!data.empty())
                values = LuaUtil::deserialize(view.sol(), data, mGlobalSerializer.get()).as<sol::table>();
            mGlobalStorage.setSectionValues(section, values);
        });
    }

    void LuaManager::mpClearGlobalStorage()
    {
        // Global storage loaded from this computer's global_storage.bin is replaced by the server's. Mod settings
        // are kept aside: the ones the server has no value for yet are put back, see mpRestoreLocalSettings.
        // World state that mods keep in other sections isn't, so a reset server doesn't get an old world's state.
        mMpLocalSettings = mGlobalStorage.getSerializedValues("Settings");
        mGlobalStorage.clearAllValues();
    }

    void LuaManager::mpRestoreLocalSettings()
    {
        if (mMpLocalSettings.empty())
            return;
        std::vector<std::tuple<std::string, std::string, std::string>> settings;
        settings.swap(mMpLocalSettings);
        mGlobalStorage.setActive(true);
        std::size_t restored = 0;
        mLua.protectedCall([&](LuaUtil::LuaView& view) {
            for (const auto& [section, key, data] : settings)
            {
                if (data.empty() || mGlobalStorage.hasValue(section, key))
                    continue;
                // Not marked as applying the server's storage, so the value is sent to the server
                mGlobalStorage.setSingleValue(section, key, LuaUtil::deserialize(view.sol(), data));
                ++restored;
            }
        });
        if (restored > 0)
            Log(Debug::Info) << "Kept " << restored << " mod settings the server had no value for";
    }

    void LuaManager::mpUpdateLocalScriptSimulation()
    {
        std::set<const LocalScripts*> suspended;
        for (const LuaUtil::ScriptsContainerWeakPtr& ptr : mActiveLocalScripts)
        {
            LocalScripts* scripts = asLocal(ptr);
            const bool simulated = mwmp::LuaSync::isLocallySimulated(scripts->getPtrOrEmpty());
            if (!simulated)
            {
                if (scripts->isActive())
                    scripts->setActive(false);
                suspended.insert(scripts);
            }
            else if (!scripts->isActive() && mMpSuspendedLocalScripts.contains(scripts))
                scripts->setActive(true);
        }
        mMpSuspendedLocalScripts = std::move(suspended);
    }
    /*
        End of tes3mp addition
    */
}
