#include "aiextensions.hpp"

#include <algorithm>
#include <chrono>
#include <string>
#include <unordered_map>
#include <stdexcept>

#include <components/debug/debuglog.hpp>

#include <components/compiler/extensions.hpp>
#include <components/compiler/opcodes.hpp>

#include <components/interpreter/interpreter.hpp>
#include <components/interpreter/opcodes.hpp>
#include <components/interpreter/runtime.hpp>

#include "../mwworld/class.hpp"
#include "../mwworld/esmstore.hpp"

#include "../mwmechanics/actorutil.hpp"
#include "../mwmechanics/aiactivate.hpp"
#include "../mwmechanics/aiescort.hpp"
#include "../mwmechanics/aiface.hpp"
#include "../mwmechanics/aifollow.hpp"
#include "../mwmechanics/aitravel.hpp"
#include "../mwmechanics/aiwander.hpp"
#include "../mwmechanics/creaturestats.hpp"
#include "../mwmechanics/greetingstate.hpp"

#include "../mwbase/environment.hpp"
#include "../mwbase/mechanicsmanager.hpp"
#include "../mwbase/world.hpp"

#include "interpretercontext.hpp"
#include "ref.hpp"

/*
    Start of tes3mp addition

    Include additional headers for multiplayer purposes
*/
#include "../mwmp/Main.hpp"
#include "../mwmp/Networking.hpp"
#include "../mwmp/LocalPlayer.hpp"
#include "../mwmp/ObjectList.hpp"
#include "../mwmp/PlayerList.hpp"
#include "../mwmp/ScriptController.hpp"
#include "../mwmp/ActorList.hpp"
#include "../mwmp/MechanicsHelper.hpp"
#include "../mwmp/CellController.hpp"
/*
    End of tes3mp addition
*/

namespace MWScript
{
    namespace Ai
    {
        /*
            tes3mp addition: ActorAI packets about AI started by scripts (dialogue results, quest and object
            scripts). The client that simulates the actor applies them (see Cell::readAi), so a follower, escort
            or dismissal works whichever player's script started it.
        */
        void sendAiPacket(const MWWorld::Ptr& actor, const MWWorld::Ptr& target, unsigned int aiAction,
            unsigned int distance = 0, unsigned int duration = 0, bool repeat = false, float x = 0.f, float y = 0.f,
            float z = 0.f)
        {
            if (!mwmp::Main::isInitialized() || !actor.isInCell() || actor.getCell()->getCell()->isEsm4()
                || mwmp::PlayerList::isDedicatedPlayer(actor))
                return;

            // Scripts often repeat the same AI command every frame (StopCombat, AiWander, ModFight...). Every
            // player's game runs them, so drop a packet identical to the last one sent about the same actor
            // within the last few seconds; a different command, or the same one later, still goes out
            {
                static std::unordered_map<std::string, std::pair<std::string, double>> lastSent;
                const std::string key = std::to_string(actor.getCellRef().getMpRefNumIndex()) + "-"
                    + std::to_string(actor.getCellRef().getMpNum()) + "-" + actor.getCellRef().getRefId().serializeText();
                std::string sig = std::to_string(aiAction) + "|" + std::to_string(distance) + "|"
                    + std::to_string(duration) + "|" + (repeat ? "1" : "0") + "|" + std::to_string(x) + ","
                    + std::to_string(y) + "," + std::to_string(z);
                if (!target.isEmpty())
                    sig += "|" + target.getCellRef().getRefId().serializeText() + "-"
                        + std::to_string(target.getCellRef().getMpNum());
                const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
                auto it = lastSent.find(key);
                if (it != lastSent.end() && it->second.first == sig && now - it->second.second < 5.0)
                    return;
                if (lastSent.size() > 4096)
                    lastSent.clear();
                lastSent[key] = { std::move(sig), now };
            }
            mwmp::BaseActor baseActor;
            baseActor.refNum = actor.getCellRef().getMpRefNumIndex();
            baseActor.mpNum = actor.getCellRef().getMpNum();
            baseActor.refId = actor.getCellRef().getRefId().serializeText();
            baseActor.aiAction = aiAction;
            baseActor.aiDistance = distance;
            baseActor.aiDuration = duration;
            baseActor.aiShouldRepeat = repeat;
            baseActor.aiCoordinates = {};
            baseActor.aiCoordinates.pos[0] = x;
            baseActor.aiCoordinates.pos[1] = y;
            baseActor.aiCoordinates.pos[2] = z;
            baseActor.hasAiTarget = !target.isEmpty();
            if (baseActor.hasAiTarget)
                baseActor.aiTarget = MechanicsHelper::getTarget(target);
            mwmp::ActorList* actorList = mwmp::Main::get().getNetworking()->getActorList();
            actorList->reset();
            actorList->cell = actor.getCell()->getCell()->getEsm3();
            actorList->addAiActor(baseActor);
            actorList->sendAiActors();
        }

        template <class R>
        class OpAiActivate : public Interpreter::Opcode1
        {
        public:
            void execute(Interpreter::Runtime& runtime, unsigned int arg0) override
            {
                MWWorld::Ptr ptr = R()(runtime);

                ESM::RefId objectID = ESM::RefId::stringRefId(runtime.getStringLiteral(runtime[0].mInteger));
                runtime.pop();

                // The value of the reset argument doesn't actually matter
                bool repeat = arg0;
                for (unsigned int i = 0; i < arg0; ++i)
                    runtime.pop();

                if (!ptr.getClass().isActor() || ptr == MWMechanics::getPlayer())
                    return;

                MWMechanics::AiActivate activatePackage(objectID, repeat);
                ptr.getClass().getCreatureStats(ptr).getAiSequence().stack(activatePackage, ptr);
                if (ScriptController::isSending()) // tes3mp addition
                {
                    const MWWorld::Ptr target = MWBase::Environment::get().getWorld()->searchPtr(objectID, false);
                    if (!target.isEmpty())
                        sendAiPacket(ptr, target, mwmp::BaseActorList::ACTIVATE);
                }
                Log(Debug::Info) << "AiActivate";
            }
        };

        template <class R>
        class OpAiTravel : public Interpreter::Opcode1
        {
        public:
            void execute(Interpreter::Runtime& runtime, unsigned int arg0) override
            {
                MWWorld::Ptr ptr = R()(runtime);

                Interpreter::Type_Float x = runtime[0].mFloat;
                runtime.pop();

                Interpreter::Type_Float y = runtime[0].mFloat;
                runtime.pop();

                Interpreter::Type_Float z = runtime[0].mFloat;
                runtime.pop();

                // The value of the reset argument doesn't actually matter
                bool repeat = arg0;
                for (unsigned int i = 0; i < arg0; ++i)
                    runtime.pop();

                if (!ptr.getClass().isActor() || ptr == MWMechanics::getPlayer())
                    return;

                MWMechanics::AiTravel travelPackage(x, y, z, repeat);
                ptr.getClass().getCreatureStats(ptr).getAiSequence().stack(travelPackage, ptr);
                if (ScriptController::isSending()) // tes3mp addition
                    sendAiPacket(ptr, {}, mwmp::BaseActorList::TRAVEL, 0, 0, repeat, x, y, z);

                Log(Debug::Info) << "AiTravel: " << x << ", " << y << ", " << z;
            }
        };

        template <class R>
        class OpAiEscort : public Interpreter::Opcode1
        {
        public:
            void execute(Interpreter::Runtime& runtime, unsigned int arg0) override
            {
                MWWorld::Ptr ptr = R()(runtime);

                ESM::RefId actorID = ESM::RefId::stringRefId(runtime.getStringLiteral(runtime[0].mInteger));
                runtime.pop();

                Interpreter::Type_Float duration = runtime[0].mFloat;
                runtime.pop();

                Interpreter::Type_Float x = runtime[0].mFloat;
                runtime.pop();

                Interpreter::Type_Float y = runtime[0].mFloat;
                runtime.pop();

                Interpreter::Type_Float z = runtime[0].mFloat;
                runtime.pop();

                // The value of the reset argument doesn't actually matter
                bool repeat = arg0;
                for (unsigned int i = 0; i < arg0; ++i)
                    runtime.pop();

                if (!ptr.getClass().isActor() || ptr == MWMechanics::getPlayer())
                    return;

                MWMechanics::AiEscort escortPackage(actorID, {}, static_cast<int>(duration), x, y, z, repeat);
                ptr.getClass().getCreatureStats(ptr).getAiSequence().stack(escortPackage, ptr);
                if (ScriptController::isSending()) // tes3mp addition
                {
                    const MWWorld::Ptr target = MWBase::Environment::get().getWorld()->searchPtr(actorID, true);
                    if (!target.isEmpty())
                        sendAiPacket(ptr, target, mwmp::BaseActorList::ESCORT, 0,
                            static_cast<unsigned int>(std::max(0.f, duration)), repeat, x, y, z);
                }

                Log(Debug::Info) << "AiEscort: " << x << ", " << y << ", " << z << ", " << duration;
            }
        };

        template <class R>
        class OpAiEscortCell : public Interpreter::Opcode1
        {
        public:
            void execute(Interpreter::Runtime& runtime, unsigned int arg0) override
            {
                MWWorld::Ptr ptr = R()(runtime);

                ESM::RefId actorID = ESM::RefId::stringRefId(runtime.getStringLiteral(runtime[0].mInteger));
                runtime.pop();

                std::string_view cellID = runtime.getStringLiteral(runtime[0].mInteger);
                runtime.pop();

                Interpreter::Type_Float duration = runtime[0].mFloat;
                runtime.pop();

                Interpreter::Type_Float x = runtime[0].mFloat;
                runtime.pop();

                Interpreter::Type_Float y = runtime[0].mFloat;
                runtime.pop();

                Interpreter::Type_Float z = runtime[0].mFloat;
                runtime.pop();

                // The value of the reset argument doesn't actually matter
                bool repeat = arg0;
                for (unsigned int i = 0; i < arg0; ++i)
                    runtime.pop();

                if (!ptr.getClass().isActor() || ptr == MWMechanics::getPlayer())
                    return;

                if (cellID.empty())
                    return;

                if (!MWBase::Environment::get().getESMStore()->get<ESM::Cell>().search(cellID))
                    return;

                MWMechanics::AiEscort escortPackage(actorID, cellID, static_cast<int>(duration), x, y, z, repeat);
                ptr.getClass().getCreatureStats(ptr).getAiSequence().stack(escortPackage, ptr);
                // tes3mp addition: the packet has no cell, so the escort ends at the coordinates
                if (ScriptController::isSending())
                {
                    const MWWorld::Ptr target = MWBase::Environment::get().getWorld()->searchPtr(actorID, true);
                    if (!target.isEmpty())
                        sendAiPacket(ptr, target, mwmp::BaseActorList::ESCORT, 0,
                            static_cast<unsigned int>(std::max(0.f, duration)), repeat, x, y, z);
                }

                Log(Debug::Info) << "AiEscort: " << x << ", " << y << ", " << z << ", " << duration;
            }
        };

        template <class R>
        class OpGetAiPackageDone : public Interpreter::Opcode0
        {
        public:
            void execute(Interpreter::Runtime& runtime) override
            {
                MWWorld::Ptr ptr = R()(runtime);

                bool done = false;
                if (ptr.getClass().isActor())
                    done = ptr.getClass().getCreatureStats(ptr).getAiSequence().isPackageDone();

                runtime.push(done);
            }
        };

        template <class R>
        class OpAiWander : public Interpreter::Opcode1
        {
        public:
            void execute(Interpreter::Runtime& runtime, unsigned int arg0) override
            {
                MWWorld::Ptr ptr = R()(runtime);

                Interpreter::Type_Integer range = static_cast<Interpreter::Type_Integer>(runtime[0].mFloat);
                runtime.pop();

                Interpreter::Type_Integer duration = static_cast<Interpreter::Type_Integer>(runtime[0].mFloat);
                runtime.pop();

                Interpreter::Type_Integer time = static_cast<Interpreter::Type_Integer>(runtime[0].mFloat);
                runtime.pop();

                // Chance for Idle is unused
                if (arg0)
                {
                    --arg0;
                    runtime.pop();
                }

                std::vector<unsigned char> idleList;
                bool repeat = false;

                // Chances for Idle2-Idle9
                for (int i = 2; i <= 9 && arg0; ++i)
                {
                    if (!repeat)
                        repeat = true;
                    auto idleValue = static_cast<unsigned char>(std::clamp(runtime[0].mInteger, 0, 255));
                    idleList.push_back(idleValue);
                    runtime.pop();
                    --arg0;
                }

                if (arg0)
                {
                    repeat = runtime[0].mInteger != 0;
                    runtime.pop();
                    --arg0;
                }

                // discard additional arguments, because we have no idea what they mean.
                for (unsigned int i = 0; i < arg0; ++i)
                    runtime.pop();

                if (!ptr.getClass().isActor() || ptr == MWMechanics::getPlayer())
                    return;

                MWMechanics::AiWander wanderPackage(range, duration, time, idleList, repeat);
                ptr.getClass().getCreatureStats(ptr).getAiSequence().stack(wanderPackage, ptr);
                // tes3mp addition: also how scripts dismiss followers
                if (ScriptController::isSending())
                    sendAiPacket(ptr, {}, mwmp::BaseActorList::WANDER, static_cast<unsigned int>(std::max(0, range)),
                        static_cast<unsigned int>(std::max(0, duration)), repeat);
            }
        };

        template <class R>
        class OpGetAiSetting : public Interpreter::Opcode0
        {
            MWMechanics::AiSetting mIndex;

        public:
            OpGetAiSetting(MWMechanics::AiSetting index)
                : mIndex(index)
            {
            }

            void execute(Interpreter::Runtime& runtime) override
            {
                MWWorld::Ptr ptr = R()(runtime);

                Interpreter::Type_Integer value = 0;
                if (ptr.getClass().isActor())
                    value = ptr.getClass().getCreatureStats(ptr).getAiSetting(mIndex).getModified(false);
                runtime.push(value);
            }
        };
        template <class R>
        class OpModAiSetting : public Interpreter::Opcode0
        {
            MWMechanics::AiSetting mIndex;

        public:
            OpModAiSetting(MWMechanics::AiSetting index)
                : mIndex(index)
            {
            }

            void execute(Interpreter::Runtime& runtime) override
            {
                MWWorld::Ptr ptr = R()(runtime);
                Interpreter::Type_Integer value = runtime[0].mInteger;
                runtime.pop();

                if (!ptr.getClass().isActor())
                    return;

                int modified = ptr.getClass().getCreatureStats(ptr).getAiSetting(mIndex).getBase() + value;

                ptr.getClass().getCreatureStats(ptr).setAiSetting(mIndex, modified);
                ptr.getClass().setBaseAISetting(ptr.getCellRef().getRefId(), mIndex, modified);

                // tes3mp addition: the client that runs this actor and the other players get the new value
                if (ScriptController::isSending() && value != 0)
                    sendAiPacket(ptr, MWWorld::Ptr(), mwmp::BaseActorList::SET_AI_SETTING,
                        static_cast<unsigned int>(mIndex), static_cast<unsigned int>(std::max(0, modified)));
            }
        };

        template <class R>
        class OpSetAiSetting : public Interpreter::Opcode0
        {
            MWMechanics::AiSetting mIndex;

        public:
            OpSetAiSetting(MWMechanics::AiSetting index)
                : mIndex(index)
            {
            }

            void execute(Interpreter::Runtime& runtime) override
            {
                MWWorld::Ptr ptr = R()(runtime);
                Interpreter::Type_Integer value = runtime[0].mInteger;
                runtime.pop();
                if (ptr.getClass().isActor())
                {
                    // tes3mp addition: track the original value, to ensure we don't send repetitive packets
                    const int initialValue = ptr.getClass().getCreatureStats(ptr).getAiSetting(mIndex).getBase();

                    ptr.getClass().getCreatureStats(ptr).setAiSetting(mIndex, value);
                    ptr.getClass().setBaseAISetting(ptr.getCellRef().getRefId(), mIndex, value);

                    // tes3mp addition: the client that runs this actor and the other players get the new value
                    if (ScriptController::isSending() && initialValue != value)
                        sendAiPacket(ptr, MWWorld::Ptr(), mwmp::BaseActorList::SET_AI_SETTING,
                            static_cast<unsigned int>(mIndex), static_cast<unsigned int>(std::max(0, value)));

                    /*
                        Start of tes3mp addition

                        Setting an actor's AI_Fight to 100 is equivalent to starting combat with the local player,
                        so send a combat packet regardless of whether we're the cell authority or not; the server
                        can decide if it wants to comply with them by forwarding them to the cell authority
                    */
                    if (ScriptController::isSending() && initialValue != value && mIndex == MWMechanics::AiSetting::Fight
                        && value == 100)
                        sendAiPacket(ptr, MWBase::Environment::get().getWorld()->getPlayerPtr(), mwmp::BaseActorList::COMBAT);
                    /*
                        End of tes3mp addition
                    */
                }
            }
        };

        template <class R>
        class OpAiFollow : public Interpreter::Opcode1
        {
        public:
            void execute(Interpreter::Runtime& runtime, unsigned int arg0) override
            {
                MWWorld::Ptr ptr = R()(runtime);

                ESM::RefId actorID = ESM::RefId::stringRefId(runtime.getStringLiteral(runtime[0].mInteger));
                runtime.pop();

                Interpreter::Type_Float duration = runtime[0].mFloat;
                runtime.pop();

                Interpreter::Type_Float x = runtime[0].mFloat;
                runtime.pop();

                Interpreter::Type_Float y = runtime[0].mFloat;
                runtime.pop();

                Interpreter::Type_Float z = runtime[0].mFloat;
                runtime.pop();

                // The value of the reset argument doesn't actually matter
                bool repeat = arg0;
                for (unsigned int i = 0; i < arg0; ++i)
                    runtime.pop();

                if (!ptr.getClass().isActor() || ptr == MWMechanics::getPlayer())
                    return;

                MWMechanics::AiFollow followPackage(actorID, {}, duration, x, y, z, repeat);
                ptr.getClass().getCreatureStats(ptr).getAiSequence().stack(followPackage, ptr);

                /*
                    Start of tes3mp addition

                    Send ActorAI packets when an actor becomes a follower, regardless of whether we're
                    the cell authority or not; the server can decide if it wants to comply with them by
                    forwarding them to the cell authority
                */
                if (ScriptController::isSending())
                {
                    MWWorld::Ptr targetPtr = MWBase::Environment::get().getWorld()->searchPtr(actorID, true);
                    if (!targetPtr.isEmpty())
                        sendAiPacket(ptr, targetPtr, mwmp::BaseActorList::FOLLOW);
                }
                /*
                    End of tes3mp addition
                */

                Log(Debug::Info) << "AiFollow: " << actorID << ", " << x << ", " << y << ", " << z << ", " << duration;
            }
        };

        template <class R>
        class OpAiFollowCell : public Interpreter::Opcode1
        {
        public:
            void execute(Interpreter::Runtime& runtime, unsigned int arg0) override
            {
                MWWorld::Ptr ptr = R()(runtime);

                ESM::RefId actorID = ESM::RefId::stringRefId(runtime.getStringLiteral(runtime[0].mInteger));
                runtime.pop();

                std::string_view cellID = runtime.getStringLiteral(runtime[0].mInteger);
                runtime.pop();

                Interpreter::Type_Float duration = runtime[0].mFloat;
                runtime.pop();

                Interpreter::Type_Float x = runtime[0].mFloat;
                runtime.pop();

                Interpreter::Type_Float y = runtime[0].mFloat;
                runtime.pop();

                Interpreter::Type_Float z = runtime[0].mFloat;
                runtime.pop();

                // The value of the reset argument doesn't actually matter
                bool repeat = arg0;
                for (unsigned int i = 0; i < arg0; ++i)
                    runtime.pop();

                if (!ptr.getClass().isActor() || ptr == MWMechanics::getPlayer())
                    return;

                MWMechanics::AiFollow followPackage(actorID, cellID, duration, x, y, z, repeat);
                ptr.getClass().getCreatureStats(ptr).getAiSequence().stack(followPackage, ptr);
                Log(Debug::Info) << "AiFollow: " << actorID << ", " << x << ", " << y << ", " << z << ", " << duration;
            }
        };

        template <class R>
        class OpGetCurrentAIPackage : public Interpreter::Opcode0
        {
        public:
            void execute(Interpreter::Runtime& runtime) override
            {
                MWWorld::Ptr ptr = R()(runtime);

                Interpreter::Type_Integer value = -1;
                if (ptr.getClass().isActor())
                {
                    const auto& stats = ptr.getClass().getCreatureStats(ptr);
                    if (!stats.isDead() || !stats.isDeathAnimationFinished())
                    {
                        value = static_cast<Interpreter::Type_Integer>(stats.getAiSequence().getLastRunTypeId());
                    }
                }

                runtime.push(value);
            }
        };

        template <class R>
        class OpGetDetected : public Interpreter::Opcode0
        {
        public:
            void execute(Interpreter::Runtime& runtime) override
            {
                MWWorld::Ptr observer = R()(runtime, false); // required=false

                ESM::RefId actorID = ESM::RefId::stringRefId(runtime.getStringLiteral(runtime[0].mInteger));
                runtime.pop();

                MWWorld::Ptr actor = MWBase::Environment::get().getWorld()->searchPtr(actorID, true, false);

                Interpreter::Type_Integer value = 0;
                if (!actor.isEmpty())
                    value = MWBase::Environment::get().getMechanicsManager()->isActorDetected(actor, observer);

                runtime.push(value);
            }
        };

        template <class R>
        class OpGetLineOfSight : public Interpreter::Opcode0
        {
        public:
            void execute(Interpreter::Runtime& runtime) override
            {

                MWWorld::Ptr source = R()(runtime);

                ESM::RefId actorID = ESM::RefId::stringRefId(runtime.getStringLiteral(runtime[0].mInteger));
                runtime.pop();

                MWWorld::Ptr dest = MWBase::Environment::get().getWorld()->searchPtr(actorID, true, false);
                bool value = false;
                if (!dest.isEmpty() && source.getClass().isActor() && dest.getClass().isActor())
                {
                    value = MWBase::Environment::get().getWorld()->getLOS(source, dest);
                }
                runtime.push(value);
            }
        };

        template <class R>
        class OpGetTarget : public Interpreter::Opcode0
        {
        public:
            void execute(Interpreter::Runtime& runtime) override
            {
                MWWorld::Ptr actor = R()(runtime);
                ESM::RefId testedTargetId = ESM::RefId::stringRefId(runtime.getStringLiteral(runtime[0].mInteger));
                runtime.pop();

                bool targetsAreEqual = false;
                if (actor.getClass().isActor())
                {
                    const MWMechanics::CreatureStats& creatureStats = actor.getClass().getCreatureStats(actor);
                    MWWorld::Ptr targetPtr;
                    if (creatureStats.getAiSequence().getCombatTarget(targetPtr))
                    {
                        if (!targetPtr.isEmpty() && targetPtr.getCellRef().getRefId() == testedTargetId)
                            targetsAreEqual = true;
                    }
                    else if (testedTargetId == "Player") // Currently the player ID is hardcoded
                    {
                        MWBase::MechanicsManager* mechMgr = MWBase::Environment::get().getMechanicsManager();
                        if (mechMgr->getGreetingState(actor) == MWMechanics::GreetingState::InProgress)
                            targetsAreEqual = true;
                    }
                }
                runtime.push(targetsAreEqual);
            }
        };

        template <class R>
        class OpStartCombat : public Interpreter::Opcode0
        {
        public:
            void execute(Interpreter::Runtime& runtime) override
            {
                MWWorld::Ptr actor = R()(runtime);
                ESM::RefId targetID = ESM::RefId::stringRefId(runtime.getStringLiteral(runtime[0].mInteger));
                runtime.pop();

                MWWorld::Ptr target = MWBase::Environment::get().getWorld()->searchPtr(targetID, true, false);
                if (!target.isEmpty() && !target.getBase()->isDeleted()
                    && !target.getClass().getCreatureStats(target).isDead())
                {
                    /*
                        Start of tes3mp addition

                        Send ActorAI packets when an actor starts combat, regardless of whether we're the
                        cell authority or not; the server can decide if it wants to comply with them by
                        forwarding them to the cell authority
                    */
                    if (ScriptController::isSending()
                        && !actor.getClass().getCreatureStats(actor).getAiSequence().isInCombat(target))
                        sendAiPacket(actor, target, mwmp::BaseActorList::COMBAT);
                    /*
                        End of tes3mp addition
                    */
                    MWBase::Environment::get().getMechanicsManager()->startCombat(actor, target, nullptr);
                }
            }
        };

        template <class R>
        class OpStopCombat : public Interpreter::Opcode0
        {
        public:
            void execute(Interpreter::Runtime& runtime) override
            {
                MWWorld::Ptr actor = R()(runtime);
                if (!actor.getClass().isActor())
                    return;
                // tes3mp addition: only a fight that's going on here needs ending elsewhere; scripts that call
                // StopCombat every frame just in case are otherwise covered by sendAiPacket's repeat filter
                const bool wasInCombat = actor.getClass().getCreatureStats(actor).getAiSequence().isInCombat();

                MWBase::Environment::get().getMechanicsManager()->stopCombat(actor);

                // tes3mp addition: the fight also ends on the client that runs this actor
                if (ScriptController::isSending() && (wasInCombat || mwmp::Main::get().getCellController()->isDedicatedActor(actor)))
                    sendAiPacket(actor, MWWorld::Ptr(), mwmp::BaseActorList::STOP_COMBAT);
            }
        };

        class OpToggleAI : public Interpreter::Opcode0
        {
        public:
            void execute(Interpreter::Runtime& runtime) override
            {
                bool enabled = MWBase::Environment::get().getMechanicsManager()->toggleAI();

                runtime.getContext().report(enabled ? "AI -> On" : "AI -> Off");
            }
        };

        template <class R>
        class OpFace : public Interpreter::Opcode0
        {
        public:
            void execute(Interpreter::Runtime& runtime) override
            {
                MWWorld::Ptr actor = R()(runtime);

                Interpreter::Type_Float x = runtime[0].mFloat;
                runtime.pop();

                Interpreter::Type_Float y = runtime[0].mFloat;
                runtime.pop();

                if (!actor.getClass().isActor() || actor == MWMechanics::getPlayer())
                    return;

                MWMechanics::AiFace facePackage(x, y);
                actor.getClass().getCreatureStats(actor).getAiSequence().stack(facePackage, actor);
            }
        };

        void installOpcodes(Interpreter::Interpreter& interpreter)
        {
            interpreter.installSegment3<OpAiActivate<ImplicitRef>>(Compiler::Ai::opcodeAIActivate);
            interpreter.installSegment3<OpAiActivate<ExplicitRef>>(Compiler::Ai::opcodeAIActivateExplicit);
            interpreter.installSegment3<OpAiTravel<ImplicitRef>>(Compiler::Ai::opcodeAiTravel);
            interpreter.installSegment3<OpAiTravel<ExplicitRef>>(Compiler::Ai::opcodeAiTravelExplicit);
            interpreter.installSegment3<OpAiEscort<ImplicitRef>>(Compiler::Ai::opcodeAiEscort);
            interpreter.installSegment3<OpAiEscort<ExplicitRef>>(Compiler::Ai::opcodeAiEscortExplicit);
            interpreter.installSegment3<OpAiEscortCell<ImplicitRef>>(Compiler::Ai::opcodeAiEscortCell);
            interpreter.installSegment3<OpAiEscortCell<ExplicitRef>>(Compiler::Ai::opcodeAiEscortCellExplicit);
            interpreter.installSegment3<OpAiWander<ImplicitRef>>(Compiler::Ai::opcodeAiWander);
            interpreter.installSegment3<OpAiWander<ExplicitRef>>(Compiler::Ai::opcodeAiWanderExplicit);
            interpreter.installSegment3<OpAiFollow<ImplicitRef>>(Compiler::Ai::opcodeAiFollow);
            interpreter.installSegment3<OpAiFollow<ExplicitRef>>(Compiler::Ai::opcodeAiFollowExplicit);
            interpreter.installSegment3<OpAiFollowCell<ImplicitRef>>(Compiler::Ai::opcodeAiFollowCell);
            interpreter.installSegment3<OpAiFollowCell<ExplicitRef>>(Compiler::Ai::opcodeAiFollowCellExplicit);
            interpreter.installSegment5<OpGetAiPackageDone<ImplicitRef>>(Compiler::Ai::opcodeGetAiPackageDone);

            interpreter.installSegment5<OpGetAiPackageDone<ExplicitRef>>(Compiler::Ai::opcodeGetAiPackageDoneExplicit);
            interpreter.installSegment5<OpGetCurrentAIPackage<ImplicitRef>>(Compiler::Ai::opcodeGetCurrentAiPackage);
            interpreter.installSegment5<OpGetCurrentAIPackage<ExplicitRef>>(
                Compiler::Ai::opcodeGetCurrentAiPackageExplicit);
            interpreter.installSegment5<OpGetDetected<ImplicitRef>>(Compiler::Ai::opcodeGetDetected);
            interpreter.installSegment5<OpGetDetected<ExplicitRef>>(Compiler::Ai::opcodeGetDetectedExplicit);
            interpreter.installSegment5<OpGetLineOfSight<ImplicitRef>>(Compiler::Ai::opcodeGetLineOfSight);
            interpreter.installSegment5<OpGetLineOfSight<ExplicitRef>>(Compiler::Ai::opcodeGetLineOfSightExplicit);
            interpreter.installSegment5<OpGetTarget<ImplicitRef>>(Compiler::Ai::opcodeGetTarget);
            interpreter.installSegment5<OpGetTarget<ExplicitRef>>(Compiler::Ai::opcodeGetTargetExplicit);
            interpreter.installSegment5<OpStartCombat<ImplicitRef>>(Compiler::Ai::opcodeStartCombat);
            interpreter.installSegment5<OpStartCombat<ExplicitRef>>(Compiler::Ai::opcodeStartCombatExplicit);
            interpreter.installSegment5<OpStopCombat<ImplicitRef>>(Compiler::Ai::opcodeStopCombat);
            interpreter.installSegment5<OpStopCombat<ExplicitRef>>(Compiler::Ai::opcodeStopCombatExplicit);
            interpreter.installSegment5<OpToggleAI>(Compiler::Ai::opcodeToggleAI);

            interpreter.installSegment5<OpSetAiSetting<ImplicitRef>>(
                Compiler::Ai::opcodeSetHello, MWMechanics::AiSetting::Hello);
            interpreter.installSegment5<OpSetAiSetting<ExplicitRef>>(
                Compiler::Ai::opcodeSetHelloExplicit, MWMechanics::AiSetting::Hello);
            interpreter.installSegment5<OpSetAiSetting<ImplicitRef>>(
                Compiler::Ai::opcodeSetFight, MWMechanics::AiSetting::Fight);
            interpreter.installSegment5<OpSetAiSetting<ExplicitRef>>(
                Compiler::Ai::opcodeSetFightExplicit, MWMechanics::AiSetting::Fight);
            interpreter.installSegment5<OpSetAiSetting<ImplicitRef>>(
                Compiler::Ai::opcodeSetFlee, MWMechanics::AiSetting::Flee);
            interpreter.installSegment5<OpSetAiSetting<ExplicitRef>>(
                Compiler::Ai::opcodeSetFleeExplicit, MWMechanics::AiSetting::Flee);
            interpreter.installSegment5<OpSetAiSetting<ImplicitRef>>(
                Compiler::Ai::opcodeSetAlarm, MWMechanics::AiSetting::Alarm);
            interpreter.installSegment5<OpSetAiSetting<ExplicitRef>>(
                Compiler::Ai::opcodeSetAlarmExplicit, MWMechanics::AiSetting::Alarm);

            interpreter.installSegment5<OpModAiSetting<ImplicitRef>>(
                Compiler::Ai::opcodeModHello, MWMechanics::AiSetting::Hello);
            interpreter.installSegment5<OpModAiSetting<ExplicitRef>>(
                Compiler::Ai::opcodeModHelloExplicit, MWMechanics::AiSetting::Hello);
            interpreter.installSegment5<OpModAiSetting<ImplicitRef>>(
                Compiler::Ai::opcodeModFight, MWMechanics::AiSetting::Fight);
            interpreter.installSegment5<OpModAiSetting<ExplicitRef>>(
                Compiler::Ai::opcodeModFightExplicit, MWMechanics::AiSetting::Fight);
            interpreter.installSegment5<OpModAiSetting<ImplicitRef>>(
                Compiler::Ai::opcodeModFlee, MWMechanics::AiSetting::Flee);
            interpreter.installSegment5<OpModAiSetting<ExplicitRef>>(
                Compiler::Ai::opcodeModFleeExplicit, MWMechanics::AiSetting::Flee);
            interpreter.installSegment5<OpModAiSetting<ImplicitRef>>(
                Compiler::Ai::opcodeModAlarm, MWMechanics::AiSetting::Alarm);
            interpreter.installSegment5<OpModAiSetting<ExplicitRef>>(
                Compiler::Ai::opcodeModAlarmExplicit, MWMechanics::AiSetting::Alarm);

            interpreter.installSegment5<OpGetAiSetting<ImplicitRef>>(
                Compiler::Ai::opcodeGetHello, MWMechanics::AiSetting::Hello);
            interpreter.installSegment5<OpGetAiSetting<ExplicitRef>>(
                Compiler::Ai::opcodeGetHelloExplicit, MWMechanics::AiSetting::Hello);
            interpreter.installSegment5<OpGetAiSetting<ImplicitRef>>(
                Compiler::Ai::opcodeGetFight, MWMechanics::AiSetting::Fight);
            interpreter.installSegment5<OpGetAiSetting<ExplicitRef>>(
                Compiler::Ai::opcodeGetFightExplicit, MWMechanics::AiSetting::Fight);
            interpreter.installSegment5<OpGetAiSetting<ImplicitRef>>(
                Compiler::Ai::opcodeGetFlee, MWMechanics::AiSetting::Flee);
            interpreter.installSegment5<OpGetAiSetting<ExplicitRef>>(
                Compiler::Ai::opcodeGetFleeExplicit, MWMechanics::AiSetting::Flee);
            interpreter.installSegment5<OpGetAiSetting<ImplicitRef>>(
                Compiler::Ai::opcodeGetAlarm, MWMechanics::AiSetting::Alarm);
            interpreter.installSegment5<OpGetAiSetting<ExplicitRef>>(
                Compiler::Ai::opcodeGetAlarmExplicit, MWMechanics::AiSetting::Alarm);

            interpreter.installSegment5<OpFace<ImplicitRef>>(Compiler::Ai::opcodeFace);
            interpreter.installSegment5<OpFace<ExplicitRef>>(Compiler::Ai::opcodeFaceExplicit);
        }
    }
}
