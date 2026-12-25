#ifndef MWLUA_LUAMANAGERIMP_H
#define MWLUA_LUAMANAGERIMP_H

#include <filesystem>
#include <map>
#include <set>

#include <components/lua/inputactions.hpp>
#include <components/lua/luastate.hpp>
#include <components/lua/scripttracker.hpp>
#include <components/lua/storage.hpp>
#include <components/lua_ui/resources.hpp>
#include <components/misc/color.hpp>

#include "../mwbase/luamanager.hpp"
#include "../mwbase/windowmanager.hpp"

#include "engineevents.hpp"
#include "globalscripts.hpp"
#include "loadscripts.hpp"
#include "localscripts.hpp"
#include "luaevents.hpp"
#include "menuscripts.hpp"
#include "object.hpp"
#include "objectlists.hpp"

namespace Misc
{
    class FrameStats;
}

namespace MWLua
{
    // \brief LuaManager is the central interface through which the engine invokes lua scripts.
    //
    // This class implements the interface defined in MWBase::LuaManager.
    // In addition to the interface, this class exposes lower level interaction between the engine
    // and the lua world.
    class LuaManager : public MWBase::LuaManager
    {
    public:
        LuaManager(const VFS::Manager* vfs, const std::filesystem::path& libsDir);
        LuaManager(const LuaManager&) = delete;
        LuaManager(LuaManager&&) = delete;
        ~LuaManager();

        // Called by engine.cpp as part of content file loading
        void initPreLoad();
        void contentFilesLoaded() override;
        void initPostLoad();

        void loadPermanentStorage(const std::filesystem::path& userConfigPath);
        void savePermanentStorage(const std::filesystem::path& userConfigPath) override;

        // \brief Executes lua handlers. Defaults to running in parallel with OSG Cull.
        //
        // The OSG Cull is expensive enough that we have "free" time to
        // execute Lua by running it in parallel. The Cull also does
        // not modify the game state, meaning we can safely read state from Lua
        // despite the concurrency. Only modifying the parts of the game state
        // that affect the scene graph is forbidden. Such modifications must
        // be queued for execution in synchronizedUpdate().
        // The parallelism can be turned off in the settings.
        void update();

        // \brief Performs one incremental garbage collection step.
        //
        // Returns true if the step finished a collection cycle. Touches the Lua state:
        // never run concurrently with anything else that does.
        bool gcStep(int steps);

        // \brief Executes latency-critical and scene graph related Lua logic.
        //
        // Called by engine.cpp from the main thread between InputManager and MechanicsManager updates.
        // Can use the scene graph and applies the actions queued during update()
        void synchronizedUpdate();

        // Normally it is called by `synchronizedUpdate` every frame.
        // Additionally must be called before making a save to ensure that there are no pending delayed
        // actions and the world is in a consistent state.
        void applyDelayedActions() override;

        // Available everywhere through the MWBase::LuaManager interface.
        // LuaManager queues these events and propagates to scripts on the next `update` call.
        void newGameStarted() override;
        void gameLoaded() override;
        void gameEnded() override;
        void noGame() override;
        void objectAddedToScene(const MWWorld::Ptr& ptr) override;
        void objectRemovedFromScene(const MWWorld::Ptr& ptr) override;
        void inputEvent(const InputEvent& event) override;
        void itemConsumed(const MWWorld::Ptr& consumable, const MWWorld::Ptr& actor) override
        {
            mEngineEvents.addToQueue(EngineEvents::OnConsume{ getId(actor), getId(consumable) });
        }
        void objectActivated(const MWWorld::Ptr& object, const MWWorld::Ptr& actor) override
        {
            mEngineEvents.addToQueue(EngineEvents::OnActivate{ getId(actor), getId(object) });
        }
        void useItem(const MWWorld::Ptr& object, const MWWorld::Ptr& actor, bool force) override;
        void objectDropped(const MWWorld::Ptr& object, const MWWorld::Ptr& actor, const osg::Vec3f& position,
            const osg::Quat& rotation) override;
        void objectPlaced(const MWWorld::Ptr& object, const MWWorld::Ptr& actor, const osg::Vec3f& position,
            const osg::Quat& rotation) override;
        void animationTextKey(const MWWorld::Ptr& actor, const std::string& key) override;
        void playAnimation(const MWWorld::Ptr& actor, const std::string& groupname,
            const MWRender::AnimPriority& priority, int blendMask, bool autodisable, float speedmult,
            std::string_view start, std::string_view stop, float startpoint, uint32_t loops,
            bool loopfallback) override;
        void animationEnded(const MWWorld::Ptr& actor, std::string_view groupname, float time, float completion,
            std::string_view startKey, std::string_view stopKey) override;
        void skillUse(const MWWorld::Ptr& actor, ESM::RefId skillId, int useType, float scale) override;
        void skillLevelUp(const MWWorld::Ptr& actor, ESM::RefId skillId, std::string_view source) override;
        void jailTimeServed(const MWWorld::Ptr& actor, int days) override;
        void onHit(const MWWorld::Ptr& attacker, const MWWorld::Ptr& victim, const MWWorld::Ptr& weapon,
            const MWWorld::Ptr& ammo, int attackType, float attackStrength, float attackWindUp, float damage,
            bool isHealth, const osg::Vec3f& hitPos, bool successful,
            MWMechanics::DamageSourceType sourceType) override;
        void exteriorCreated(MWWorld::CellStore& cell) override
        {
            mEngineEvents.addToQueue(EngineEvents::OnNewExterior{ cell });
        }
        void objectTeleported(const MWWorld::Ptr& ptr) override;
        void questUpdated(const ESM::RefId& questId, int stage) override;
        void uiModeChanged(const MWWorld::Ptr& arg) override;
        void viewportResized(int width, int height) override;
        void actorDied(const MWWorld::Ptr& actor) override;
        void onDialogueResponse(
            const MWWorld::Ptr& actor, const ESM::DialInfo& info, const ESM::Dialogue& record) override;
        void applyMagicEffects(ESM::RefId id, const MWWorld::Ptr& caster, ESM::RefNum item, const MWWorld::Ptr& target,
            const std::vector<ESM::IndexedENAMstruct>& effects, bool ignoreReflect, bool ignoreSpellAbsorption,
            bool stackable, bool isReflect) override;
        void magicProjectileHit(ESM::RefId spellId, const MWWorld::Ptr& caster, ESM::RefNum item,
            const MWWorld::Ptr& victim, const osg::Vec3f& position, const osg::Vec3f& normal) override;

        MWBase::LuaManager::ActorControls* getActorControls(const MWWorld::Ptr&) const override;

        void clear() override; // should be called before loading game or starting a new game to reset internal state.
        void setupPlayer(const MWWorld::Ptr& ptr) override; // Should be called once after each "clear".

        // Used only in Lua bindings
        void addCustomLocalScript(const MWWorld::Ptr&, int scriptId, std::string_view initData);
        void addUIMessage(
            std::string_view message, MWGui::ShowInDialogueMode mode = MWGui::ShowInDialogueMode_IfPossible)
        {
            mUIMessages.emplace_back(message, mode);
        }
        void addInGameConsoleMessage(const std::string& msg, const Misc::Color& color)
        {
            mInGameConsoleMessages.push_back({ msg, color });
        }

        // Some changes to the game world can not be done from the scripting thread (because it runs in parallel with
        // OSG Cull), so we need to queue it and apply from the main thread.
        void addAction(std::function<void()> action, std::string_view name = {});
        void addTeleportPlayerAction(std::function<void()> action);

        // Saving
        void write(ESM::ESMWriter& writer, Loading::Listener& progress) override;
        void saveLocalScripts(const MWWorld::Ptr& ptr, ESM::LuaScripts& data) override;

        // Loading from a save
        void readRecord(ESM::ESMReader& reader, uint32_t type) override;
        void loadLocalScripts(const MWWorld::Ptr& ptr, const ESM::LuaScripts& data) override;
        void setContentFileMapping(const std::map<int, int>& mapping) override { mContentFileMapping = mapping; }

        // At the end of the next `synchronizedUpdate` drops script cache and reloads all scripts.
        // Calls `onSave` and `onLoad` for every script.
        void reloadAllScripts() override { mReloadAllScriptsRequested = true; }

        void handleConsoleCommand(
            const std::string& consoleMode, const std::string& command, const MWWorld::Ptr& selectedPtr) override;

        // Used to call Lua callbacks from C++
        void queueCallback(LuaUtil::Callback callback, sol::main_object arg)
        {
            mQueuedCallbacks.push_back({ std::move(callback), std::move(arg) });
        }

        // Wraps Lua callback into an std::function.
        // NOTE: Resulted function is not thread safe. Can not be used while LuaManager::update() or
        //       any other Lua-related function is running.
        template <class Arg>
        std::function<void(Arg)> wrapLuaCallback(const LuaUtil::Callback& c)
        {
            return [this, c](Arg arg) {
                this->queueCallback(c, sol::main_object(this->mLua.unsafeState(), sol::in_place, arg));
            };
        }

        LuaUi::ResourceManager* uiResourceManager() { return &mUiResourceManager; }

        bool isProcessingInputEvents() const { return mProcessingInputEvents; }

        void reportStats(unsigned int frameNumber, Misc::FrameStats& stats) const;
        std::string formatResourceUsageStats() const override;

        LuaUtil::InputAction::Registry& inputActions() { return mInputActions; }
        LuaUtil::InputTrigger::Registry& inputTriggers() { return mInputTriggers; }

        void sendLocalEvent(
            const MWWorld::Ptr& target, const std::string& name, const std::optional<sol::table>& data = std::nullopt);

        bool isSynchronizedUpdateRunning() const { return mRunningSynchronizedUpdates; }

        /*
            Start of tes3mp addition

            Used by mwmp::LuaSync, from the thread that runs Lua. Event and storage data is in local form.
        */
        // Starts (or restarts, when this client gains or loses the Lua world authority) the global scripts that run
        // on this client. `authorityState` is the saved state of authority mode scripts, from the server.
        // `clientState`: the saved state of this player's client mode global scripts, from the server
        // Returns true when authority mode scripts started a new world (their onNewGame ran), so the caller sends
        // their state to the server right away
        bool mpStartGlobalScripts(bool authority, const std::string* authorityState, const std::string* clientState);
        std::string mpSaveClientGlobalScripts();
        // Saved state of authority mode scripts, in network form
        std::string mpSaveAuthorityScripts();
        // Names of the events that the running authority mode global scripts handle
        std::vector<std::string> mpAuthorityHandledEvents();
        void mpDeliverGlobalEvent(std::string name, std::string data, bool authorityOnly);
        void mpDeliverLocalEvent(ESM::RefNum target, std::string name, std::string data);
        // Make a global script call that another client sent for an object this client simulates
        void mpRemoteCall(ESM::RefNum target, const std::string& op, std::string_view data);
        void mpChangeLocalScript(const MWWorld::Ptr& ptr, bool add, const sol::table& args);
        // Play a sound, visual effect or animation that a script of another client played
        void mpApplyEffect(ESM::RefNum target, const std::string& op, std::string_view data);
        // Set a world item's condition, enchantment charge or soul that another client changed
        void mpSetItemData(ESM::RefNum target, const std::string& property, std::string_view data);
        void mpSetStorageValue(std::string_view section, std::string_view key, std::string_view data);
        void mpResetStorageSection(std::string_view section, std::string_view data);
        void mpClearGlobalStorage();
        // Puts back this player's own mod settings (persistent "Settings..." sections) that the server's storage
        // has no value for, which sends them to the server
        void mpRestoreLocalSettings();
        // Saved state of the local player's PLAYER scripts and of objects' local scripts, in network form
        std::string mpSavePlayerScripts();
        void mpLoadPlayerScripts(std::string_view data);
        std::string mpSaveLocalScripts(const MWWorld::Ptr& ptr);
        void mpLoadLocalScripts(const MWWorld::Ptr& ptr, std::string_view data);
        // Objects in the scene with local scripts that this client simulates
        void mpForEachSimulatedLocalScripts(const std::function<void(const MWWorld::Ptr&)>& callback);
        /*
            End of tes3mp addition
        */

    private:
        void initConfiguration(bool reload);
        LocalScripts* createLocalScripts(const MWWorld::Ptr& ptr,
            std::optional<LuaUtil::ScriptIdsWithInitializationData> autoStartConf = std::nullopt);
        void reloadAllScriptsImpl();
        void synchronizedUpdateUnsafe();

        /*
            Start of tes3mp addition
        */
        LuaUtil::ScriptIdsWithInitializationData mpGlobalConf(bool authority) const;
        void mpUpdateLocalScriptSimulation();
        std::string mpEncodeScripts(const ESM::LuaScripts& saved) const;
        ESM::LuaScripts mpDecodeScripts(std::string_view data, std::string_view what) const;
        void mpRemoveEngineScripts(ESM::LuaScripts& saved) const;
        bool mpIsEngineScript(int scriptId) const;

        class MpStorageListener;
        std::unique_ptr<MpStorageListener> mMpStorageListener;
        bool mMpApplyingStorage = false;
        // Local scripts of objects in the scene that another client simulates; they are inactive here
        std::set<const LocalScripts*> mMpSuspendedLocalScripts;
        // Objects whose mod scripts wait for the global scripts, which start once the server sent its script policy:
        // mods' local scripts read what their global scripts set up (settings, storage). Saved state that the server
        // sent for them meanwhile is kept until they start
        std::vector<LuaUtil::ScriptsContainerWeakPtr> mMpDeferredLocalScripts;
        std::map<const LocalScripts*, ESM::LuaScripts> mMpDeferredLocalState;
        // Scripts that were added to objects at runtime (go-home, MercyCAO), sent by the server before the global
        // scripts started: they wait too, by object, since they have no container yet
        std::vector<std::pair<ESM::RefNum, ESM::LuaScripts>> mMpDeferredRuntimeScripts;
        // The player's mod scripts and their saved state, when the server sent them before the global scripts
        // started: player scripts use the global scripts' settings, interfaces and the player's cell
        std::optional<std::string> mMpDeferredPlayerScripts;
        // This player's own mod settings, kept from global_storage.bin when the server's storage replaces it
        std::vector<std::tuple<std::string, std::string, std::string>> mMpLocalSettings;
        void mpStartDeferredLocalScripts();
        /*
            End of tes3mp addition
        */

        bool mInitialized = false;
        bool mGlobalScriptsStarted = false;
        bool mProcessingInputEvents = false;
        bool mApplyingDelayedActions = false;
        bool mRunningTeleportHandlers = false; // tes3mp addition
        bool mNewGameStarted = false;
        bool mReloadAllScriptsRequested = false;
        bool mRunningSynchronizedUpdates = false;
        LuaUtil::ScriptsConfiguration mConfiguration;
        LuaUtil::LuaState mLua;
        // tes3mp addition: openmw.types of global scripts and the dispatcher of mpRemoteCall; after mLua, so they are
        // released before it
        sol::object mMpGlobalTypes;
        sol::protected_function mMpRemoteCall;
        LuaUi::ResourceManager mUiResourceManager;
        std::map<std::string, sol::object> mLocalPackages;
        std::map<std::string, sol::object> mPlayerPackages;

        LoadScripts mLoadScripts{ &mLua };
        MenuScripts mMenuScripts{ &mLua };
        GlobalScripts mGlobalScripts{ &mLua };
        // Walked four times a frame, inserted into rarely, so a sorted vector beats a set here.
        // Sorted by container address; a duplicate would dispatch its handlers twice.
        std::vector<LuaUtil::ScriptsContainerWeakPtr> mActiveLocalScripts;
        std::vector<LuaUtil::ScriptsContainerWeakPtr> mQueuedAutoStartedScripts;
        ObjectLists mObjectLists;

        MWWorld::Ptr mPlayer;

        LuaEvents mLuaEvents{ mGlobalScripts, mMenuScripts };
        EngineEvents mEngineEvents{ mGlobalScripts };
        std::vector<MWBase::LuaManager::InputEvent> mInputEvents;
        std::vector<MWBase::LuaManager::InputEvent> mMenuInputEvents;

        std::unique_ptr<LuaUtil::UserdataSerializer> mGlobalSerializer;
        std::unique_ptr<LuaUtil::UserdataSerializer> mLocalSerializer;

        std::map<int, int> mContentFileMapping;
        std::unique_ptr<LuaUtil::UserdataSerializer> mGlobalLoader;
        std::unique_ptr<LuaUtil::UserdataSerializer> mLocalLoader;

        struct CallbackWithData
        {
            LuaUtil::Callback mCallback;
            sol::main_object mArg;
        };
        std::vector<CallbackWithData> mQueuedCallbacks;

        // Queued actions that should be done in main thread. Processed by applyQueuedChanges().
        class DelayedAction
        {
        public:
            DelayedAction(LuaUtil::LuaState* state, std::function<void()> fn, std::string_view name);
            void apply() const;

        private:
            std::string mCallerTraceback;
            std::function<void()> mFn;
            std::string mName;
        };
        std::vector<DelayedAction> mActionQueue;
        std::optional<DelayedAction> mTeleportPlayerAction;
        std::vector<std::pair<std::string, MWGui::ShowInDialogueMode>> mUIMessages;
        std::vector<std::pair<std::string, Misc::Color>> mInGameConsoleMessages;
        std::optional<ObjectId> mDelayedUiModeChangedArg;

        LuaUtil::LuaStorage mGlobalStorage;
        LuaUtil::LuaStorage mPlayerStorage;

        LuaUtil::InputAction::Registry mInputActions;
        LuaUtil::InputTrigger::Registry mInputTriggers;

        LuaUtil::ScriptTracker mScriptTracker;
    };

}

#endif // MWLUA_LUAMANAGERIMP_H
