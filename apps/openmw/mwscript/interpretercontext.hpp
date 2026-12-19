#ifndef GAME_SCRIPT_INTERPRETERCONTEXT_H
#define GAME_SCRIPT_INTERPRETERCONTEXT_H

#include <map>
#include <memory>
#include <utility>
#include <stdexcept>

#include <components/esm/refid.hpp>
#include <components/interpreter/context.hpp>

#include "globalscripts.hpp"

#include "../mwworld/ptr.hpp"
#include "../mwmp/ScriptSync.hpp" // tes3mp addition

namespace MWScript
{
    class Locals;

    class MissingImplicitRefError : public std::runtime_error
    {
    public:
        MissingImplicitRefError();
    };

    class InterpreterContext : public Interpreter::Context
    {
        Locals* mLocals;
        mutable MWWorld::Ptr mReference;
        std::shared_ptr<GlobalScriptDesc> mGlobalScriptDesc;

        /// If \a id is empty, a reference the script is run from is returned or in case
        /// of a non-local script the reference derived from the target ID.
        const MWWorld::Ptr getReferenceImp(
            const ESM::RefId& id = ESM::RefId(), bool activeOnly = false, bool doThrow = true) const;

        const Locals& getMemberLocals(bool global, ESM::RefId& id) const;
        ///< \a id is changed to the respective script ID, if \a id wasn't a script ID before

        Locals& getMemberLocals(bool global, ESM::RefId& id);
        ///< \a id is changed to the respective script ID, if \a id wasn't a script ID before

        /// Throws an exception if local variable can't be found.
        int findLocalVariableIndex(const ESM::RefId& scriptId, std::string_view name, char type) const;

    public:
        /*
            Start of tes3mp addition

            Useful boolean for setting whether scripts send packets, set to false by default
            to avoid massive packet spam
        */
        bool sendPackets = false;

        /*
            Used for tracking and checking the type of this InterpreterContext, as well as
            its current script
        */
        unsigned short mContextType = CONSOLE;
        ESM::RefId mCurrentScriptName;

        unsigned short getContextType() const override;

        ESM::RefId getCurrentScriptName() const override;

        void trackContextType(unsigned short contextType) override;

        void trackCurrentScriptName(const ESM::RefId& name) override;

        /*
            Local variables changed during this run of a script, sent together when the run is over: a variable set
            then reset in the same run is not sent, so other clients can't carry out the same quest step in between
        */
        std::map<std::pair<int, int>, std::pair<double, double>> mMpLocalChanges;
        ESM::RefId mMpLocalScript; // the script mLocals belongs to, if its changes may have to be sent
        const mwmp::ScriptSync::ScriptRules* mMpRules = nullptr;
        bool mMpSendsAllLocals = false;
        // Send changes to the local variables of mReference, which has this script
        void mpTrackLocals(const ESM::RefId& script);
        bool mpGlobalChanging(std::string_view name, int variableType, double oldValue, double newValue);
        void mpMemberChanged(const ESM::RefId& objectId, const ESM::RefId& script, std::string_view name,
            int variableType, int index, double oldValue, double newValue, bool global);
        void mpRecordLocal(int variableType, int index, double oldValue, double newValue);
        void mpFlushLocals();
        ~InterpreterContext() override;
        /*
            End of tes3mp addition
        */

        InterpreterContext(std::shared_ptr<GlobalScriptDesc> globalScriptDesc);


        InterpreterContext(MWScript::Locals* locals, const MWWorld::Ptr& reference);
        ///< The ownership of \a locals is not transferred. 0-pointer allowed.

        ESM::RefId getTarget() const override;

        int getLocalShort(int index) const override;

        int getLocalLong(int index) const override;

        float getLocalFloat(int index) const override;

        void setLocalShort(int index, int value) override;

        void setLocalLong(int index, int value) override;

        void setLocalFloat(int index, float value) override;

        using Interpreter::Context::messageBox;

        void messageBox(std::string_view message, const std::vector<std::string>& buttons) override;

        void report(const std::string& message) override;
        ///< By default, do nothing.

        int getGlobalShort(std::string_view name) const override;

        int getGlobalLong(std::string_view name) const override;

        float getGlobalFloat(std::string_view name) const override;

        void setGlobalShort(std::string_view name, int value) override;

        void setGlobalLong(std::string_view name, int value) override;

        void setGlobalFloat(std::string_view name, float value) override;

        std::vector<std::string> getGlobals() const override;

        char getGlobalType(std::string_view name) const override;

        std::string getActionBinding(std::string_view action) const override;

        std::string_view getActorName() const override;

        std::string_view getNPCRace() const override;

        std::string_view getNPCClass() const override;

        std::string_view getNPCFaction() const override;

        std::string_view getNPCRank() const override;

        std::string_view getPCName() const override;

        std::string_view getPCRace() const override;

        std::string_view getPCClass() const override;

        std::string_view getPCRank() const override;

        std::string_view getPCNextRank() const override;

        int getPCBounty() const override;

        std::string_view getCurrentCellName() const override;

        void executeActivation(const MWWorld::Ptr& ptr, const MWWorld::Ptr& actor);
        ///< Execute the activation action for this ptr. If ptr is mActivated, mark activation as handled.

        int getMemberShort(ESM::RefId id, std::string_view name, bool global) const override;

        int getMemberLong(ESM::RefId id, std::string_view name, bool global) const override;

        float getMemberFloat(ESM::RefId id, std::string_view name, bool global) const override;

        void setMemberShort(ESM::RefId id, std::string_view name, int value, bool global) override;

        void setMemberLong(ESM::RefId id, std::string_view name, int value, bool global) override;

        void setMemberFloat(ESM::RefId id, std::string_view name, float value, bool global) override;

        MWWorld::Ptr getReference(bool required = true) const;
        ///< Reference, that the script is running from (can be empty)

        void updatePtr(const MWWorld::Ptr& base, const MWWorld::Ptr& updated);
        ///< Update the Ptr stored in mReference, if there is one stored there. Should be called after the reference has
        ///< been moved to a new cell.
    };
}

#endif
