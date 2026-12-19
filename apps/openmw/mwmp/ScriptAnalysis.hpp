#ifndef OPENMW_MWMP_SCRIPTANALYSIS_HPP
#define OPENMW_MWMP_SCRIPTANALYSIS_HPP

#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/*
    Finds out from the text of mwscripts and dialogue results what their variables are about, so the ones that
    describe the world can be shared between players without anyone having to list them, see
    docs/tes3mp/lua-multiplayer.md

    Every client has the same content files and so reaches the same conclusions. When in doubt a variable is left
    alone, which keeps it each client's own.

    This only depends on the standard library, so it can be tried on a list of scripts outside of the game.
*/
namespace mwmp::ScriptAnalysis
{
    struct Source
    {
        bool mIsDialogue = false; // a dialogue result, run on the client of the player who talks
        std::string mId; // the script's id, or anything to tell dialogue results apart
        std::string_view mText;
    };

    enum class GlobalScope : std::uint8_t
    {
        None, // nothing sets it, or every client works it out again all the time
        Personal, // about one player
        Shared // about the world, or about a quest
    };

    struct ScriptInfo
    {
        // Local variables that are the same for everyone, in lower case
        std::set<std::string, std::less<>> mSharedLocals;
        // The ones among them that every client's copy of the script changes by itself at about the same time, so
        // it's enough if one client sends them
        std::set<std::string, std::less<>> mSettledLocals;
        // Started with StartScript and only about the world: one client can run it for everyone
        bool mIsSharedGlobalScript = false;
        // Shows and hides (or locks and unlocks) something depending on how close the player is
        bool mSwitchesByProximity = false;
        // Moves objects in a way that only depends on shared variables, so they end up in the same place for everyone
        bool mMovesWithSharedState = false;
        // Adds items to containers and characters or removes them, depending on shared variables only, so it does it
        // once for everyone
        bool mSharesItems = false;
        // ... and every client's copy of the script does so by itself, so one client's is enough
        bool mSettledItems = true;
    };

    struct Result
    {
        std::unordered_map<std::string, GlobalScope> mGlobals; // by id in lower case
        std::unordered_map<std::string, ScriptInfo> mScripts; // by id in lower case
        // The scripts that run from the start of the game and the ones they start, by id in lower case
        std::unordered_set<std::string> mStartupScripts;
    };

    /// @param isGlobal Whether a name in lower case is a global variable
    /// @param startupScripts The scripts that run from the start of the game, in lower case
    Result analyse(const std::vector<Source>& sources, const std::function<bool(const std::string&)>& isGlobal,
        const std::vector<std::string>& startupScripts);
}

#endif
