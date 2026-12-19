#ifndef OPENMW_MWMP_SCRIPTSYNC_HPP
#define OPENMW_MWMP_SCRIPTSYNC_HPP

#include <chrono>
#include <cstdint>
#include <deque>
#include <future>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <components/esm/refid.hpp>
#include <components/esm3/cellref.hpp>
#include <components/openmw-mp/Base/BaseWorldstate.hpp>

#include "../mwworld/ptr.hpp"

#include "ScriptAnalysis.hpp"

namespace ESM
{
    struct GlobalScript;
}

namespace mwmp
{
    /*
        Keeps what mwscripts do the same for everyone, see docs/tes3mp/lua-multiplayer.md

        Every client runs the scripts of the objects in its loaded cells and its own global scripts. This class
        decides which variable changes are sent (ScriptAnalysis tells what each variable is about), limits how often
        that happens, and gives every global script that is only about the world one client that runs it.

        Only used from the main thread.
    */
    class ScriptSync
    {
    public:
        static ScriptSync& get();

        // What to do with one local variable of a script
        enum LocalRule : std::uint8_t
        {
            RULE_NONE = 0,
            RULE_SHARED = 1,
            RULE_SETTLED = 2 // every client's copy changes it by itself, so only the object's authority sends it
        };

        struct ScriptRules
        {
            const ScriptAnalysis::ScriptInfo* mInfo = nullptr;
            std::vector<std::uint8_t> mShorts;
            std::vector<std::uint8_t> mLongs;
            std::vector<std::uint8_t> mFloats;
            bool mHasSharedLocals = false;

            std::uint8_t get(int variableType, int index) const;
        };

        struct LocalChange
        {
            int mType; // VARIABLE_TYPE
            int mIndex;
            double mOldValue;
            double mNewValue;
        };

        enum class ItemChange
        {
            ApplyHere, // without telling anyone
            Share, // apply it here and send it
            LeaveToOthers // the client that simulates the object does it
        };

        // Settings from the server (ID_CLIENT_SCRIPT_SETTINGS)
        void applySettings(const BaseWorldstate& settings);
        bool isListedScript(const ESM::RefId& id) const;
        bool isListedGlobal(std::string_view id) const;

        // Rules for the script's local variables, or null when the script has nothing to share
        const ScriptRules* getRules(const ESM::RefId& script);

        // Local variables changed by `runningScript` (or by dialogue, if it's empty) on an object with script `script`
        void localsChanged(const MWWorld::Ptr& ptr, const ESM::RefId& script, const std::vector<LocalChange>& changes,
            unsigned short packetOrigin, const ESM::RefId& runningScript, bool sendAll);
        // Whether to apply a local variable another player's client sent
        bool acceptsLocal(const MWWorld::Ptr& ptr, int variableType, int index, double value);

        // A global variable is about to change. False when the world's value has to be kept
        bool globalChanging(std::string_view id, int variableType, double oldValue, double newValue,
            unsigned short packetOrigin, const ESM::RefId& runningScript, bool sendAlways);
        void globalReceived(const std::string& id);

        // Whether to ask the server now to show or hide an object, or to change its lock
        bool requestsState(const MWWorld::Ptr& ptr, bool enabled, unsigned short packetOrigin, const ESM::RefId& script);
        bool requestsLock(const MWWorld::Ptr& ptr, int level, unsigned short packetOrigin, const ESM::RefId& script);

        ItemChange getItemChange(const MWWorld::Ptr& ptr, unsigned short packetOrigin, const ESM::RefId& script);

        // An object moved or rotated by a script: where it comes to rest is sent
        void objectMoved(const MWWorld::Ptr& ptr, unsigned short packetOrigin, const ESM::RefId& script);

        // Scripts that run on one client for everyone use these to find out about every player
        bool asksAboutEveryPlayer(unsigned short packetOrigin, const ESM::RefId& script);
        static bool isAnyPlayerInCell(std::string_view cellName);
        static float getNearestPlayerDistance(const MWWorld::Ptr& from, float localDistance);

        // Global scripts
        bool holdsGlobalScripts();
        bool runsHere(const ESM::RefId& script);
        // False when another player's client runs the script already
        bool scriptStarting(const ESM::RefId& script);
        void scriptStopping(const ESM::RefId& script);
        void globalScriptVariableSet(const ESM::RefId& script, std::string_view name, double value);

        // Messages of the kinds SCRIPT_STATE and PLAYER_SCRIPTS
        void receive(const LuaMessage& message);

        void update(float dt);

    private:
        using Clock = std::chrono::steady_clock;

        // Lets a few changes through at once, and then fewer and fewer the longer it goes on
        struct Limiter
        {
            float mTokens = 4.f;
            float mRefill = 4.f; // seconds for one
            Clock::time_point mLast = Clock::now();

            bool take(float longestRefill);
        };

        struct SentLocal
        {
            Limiter mLimiter;
            bool mIsPending = false;
            ESM::RefId mScript;
            unsigned short mPacketOrigin = 0;
            // Values it had here a moment ago
            std::deque<std::pair<double, Clock::time_point>> mPassed;
        };

        struct SentGlobal
        {
            Limiter mLimiter;
            bool mIsPending = false;
            int mType = 0;
            bool mIsShared = false;
        };

        struct Request
        {
            Limiter mLimiter;
            int mWanted = 0;
            Clock::time_point mSent;
            bool mIsPending = false;
            ESM::RefId mScript;
            unsigned short mPacketOrigin = 0;
        };

        struct MovedObject
        {
            Limiter mLimiter;
            Clock::time_point mTouched; // last time a script moved it, or set the position it has already
            Clock::time_point mLastMove;
            ESM::Position mPosition; // where it was at the last update
            ESM::Position mSentPosition;
        };

        struct SharedScript
        {
            bool mRunning = false;
            std::uint64_t mOwner = 0;
            std::string mSentNumbers; // without floats, which are mostly timers
            std::string mSentState;
            bool mWasSent = false;
            Clock::time_point mLastSent;
        };

        bool isActive();
        void startAnalysis();
        const ScriptAnalysis::Result* getAnalysis();
        const ScriptAnalysis::ScriptInfo* getInfo(const ESM::RefId& script);
        bool isSharedScript(const ESM::RefId& script);

        bool requestsChange(const MWWorld::Ptr& ptr, bool isLock, int wanted, int current, unsigned short packetOrigin,
            const ESM::RefId& script);
        void sendRequest(const MWWorld::Ptr& ptr, bool isLock, const Request& request);
        void sendLocals(const MWWorld::Ptr& ptr, const std::vector<LocalChange>& changes, unsigned short packetOrigin,
            const ESM::RefId& script);

        void sendPending();
        // The object's number, which identifies it on this client
        static ESM::RefNum getRefNum(const MWWorld::Ptr& ptr);
        void sendRestingObjects();
        void updateSharedScripts();
        void sendSharedScript(const ESM::RefId& id, SharedScript& script, bool force);
        void updatePlayerScripts(float dt);
        static std::string saveScript(const ESM::GlobalScript& script, bool withFloats);
        static bool readScript(std::string_view line, ESM::GlobalScript& script);

        bool mDetects = false;
        std::unordered_set<ESM::RefId> mListedScripts;
        std::unordered_set<std::string> mListedGlobals; // in lower case, like the ones below
        std::unordered_set<std::string> mIgnoredGlobals;

        bool mAnalysisStarted = false;
        std::future<ScriptAnalysis::Result> mPendingAnalysis;
        bool mHasAnalysis = false;
        ScriptAnalysis::Result mAnalysis;
        std::unordered_map<ESM::RefId, ScriptRules> mRules;

        std::map<std::tuple<ESM::RefNum, int, int>, SentLocal> mLocals; // object, type, index
        std::unordered_map<std::string, SentGlobal> mGlobals;
        std::unordered_set<std::string> mReceivedGlobals;
        std::map<std::pair<ESM::RefNum, bool>, Request> mRequests; // object, is it about the lock
        std::map<ESM::RefNum, MovedObject> mMoved;

        std::unordered_map<ESM::RefId, SharedScript> mSharedScripts;
        bool mHasPlayerScripts = false; // the server sent the player's stored scripts
        bool mScriptsStarted = false;
        float mLoggedInTime = 0.f;
        float mScriptTime = 0.f; // since global scripts started
        float mTimer = 0.f;
        float mPlayerScriptTimer = 0.f;
        std::string mSentPlayerScripts;
        std::string mSentRunningScripts;
    };
}

#endif // OPENMW_MWMP_SCRIPTSYNC_HPP
