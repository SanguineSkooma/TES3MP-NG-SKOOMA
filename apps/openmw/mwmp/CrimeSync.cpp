#include "CrimeSync.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <components/esm3/loadgmst.hpp>
#include <components/openmw-mp/Base/BaseWorldstate.hpp>
#include <components/openmw-mp/TimedLog.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/mechanicsmanager.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwbase/world.hpp"
#include "../mwmechanics/aicombat.hpp"
#include "../mwmechanics/aipackage.hpp"
#include "../mwmechanics/aipursue.hpp"
#include "../mwmechanics/aisequence.hpp"
#include "../mwmechanics/creaturestats.hpp"
#include "../mwmechanics/npcstats.hpp"
#include "../mwworld/player.hpp"
#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/esmstore.hpp"
#include "../mwworld/worldmodel.hpp"

#include "CellController.hpp"
#include "LocalPlayer.hpp"
#include "LuaSync.hpp"
#include "LuaWorldSync.hpp"
#include "Main.hpp"
#include "PlayerList.hpp"

namespace mwmp
{
    namespace
    {
        constexpr std::string_view sPrefix = "Crime.";
        constexpr std::string_view sCommitted = "Crime.committed";
        constexpr std::string_view sArrest = "Crime.arrest";
        constexpr std::string_view sGuardAttacks = "Crime.guardAttacks";
        constexpr std::string_view sPursue = "Crime.pursue";
        constexpr std::string_view sAttack = "Crime.attack";
        constexpr std::string_view sFights = "Crime.fights";

        // How long an arrest waits for the player to finish a conversation
        constexpr float sArrestWait = 60.f;
        constexpr float sArrestDistance = 1000.f;

        // Actors simulated here that are after other clients' players because of a crime -> those players' guids
        std::map<ESM::RefNum, std::set<std::uint64_t>> sInvolved;

        // See isCrimeVictim
        std::set<ESM::RefNum> sCrimeVictims;

        // What was last said about the fights of actors simulated here
        struct SentFights
        {
            std::string mData;
            float mAge = 0.f;
        };
        std::map<ESM::RefNum, SentFights> sSentFights;
        constexpr float sFightsInterval = 0.5f;
        constexpr float sFightsRepeat = 5.f; // for players who have just come to the area

        // The fights of actors other clients simulate
        struct KnownFights
        {
            std::string mData;
            std::chrono::steady_clock::time_point mTime;
        };
        std::map<std::string, KnownFights> sKnownFights;
        // The client that simulated an actor can be gone for a while before another one takes over
        constexpr auto sFightsValid = std::chrono::seconds(60);

        struct PendingArrest
        {
            NetObjectId mGuard;
            float mTimeLeft = 0.f;
        };
        std::optional<PendingArrest> sPendingArrest;

        // Many witnesses and repeated hits ask for the same thing within moments
        bool isRepeated(const std::string& key, std::chrono::milliseconds window)
        {
            using Clock = std::chrono::steady_clock;
            static std::map<std::string, Clock::time_point> sent;
            const Clock::time_point now = Clock::now();
            const auto it = sent.find(key);
            if (it != sent.end() && now - it->second < window)
                return true;
            if (sent.size() > 1024)
                sent.clear();
            sent[key] = now;
            return false;
        }

        MWWorld::Ptr getPlayer()
        {
            return MWBase::Environment::get().getWorld()->getPlayerPtr();
        }

        NetObjectId toNetObject(const MWWorld::Ptr& ptr)
        {
            return LuaSync::get().toNetObject(ptr.getCellRef().getRefNum());
        }

        MWWorld::Ptr toPtr(const NetObjectId& id)
        {
            const ESM::RefNum refNum = LuaSync::get().toLocalObject(id);
            return refNum.isSet() ? MWBase::Environment::get().getWorldModel()->getPtr(refNum) : MWWorld::Ptr();
        }

        void write(std::ostream& stream, const NetObjectId& id)
        {
            stream << static_cast<int>(id.kind) << ' ' << id.refNumIndex << ' ' << id.contentFile << ' ' << id.mpNum
                   << ' ' << id.guid << ' ';
        }

        bool read(std::istream& stream, NetObjectId& id)
        {
            int kind = 0;
            if (!(stream >> kind >> id.refNumIndex >> id.contentFile >> id.mpNum >> id.guid))
                return false;
            if (kind <= NetObjectId::NONE || kind > NetObjectId::PLAYER)
                return false;
            id.kind = static_cast<NetObjectId::Kind>(kind);
            return true;
        }

        // To the client that simulates the target, or with EFFECT to everyone else in the target's cell
        void send(std::string_view name, const MWWorld::Ptr& target, std::string data,
            LuaMessage::Kind kind = LuaMessage::REMOTE_CALL)
        {
            LuaMessage message;
            message.kind = kind;
            message.name = name;
            message.target = toNetObject(target);
            if (message.target.kind == NetObjectId::NONE)
                return;
            if (target.isInCell() && !target.getCell()->getCell()->isEsm4())
                message.cell = target.getCell()->getCell()->getEsm3().getShortDescription();
            message.data = std::move(data);
            LuaSync::get().queue(std::move(message));
        }

        std::string describe(const MWWorld::Ptr& ptr)
        {
            return ptr.getCellRef().getRefId().toDebugString() + " " + std::to_string(ptr.getCellRef().getMpRefNumIndex())
                + "-" + std::to_string(ptr.getCellRef().getMpNum());
        }

        std::string nameOf(const MWWorld::Ptr& player)
        {
            return std::string(player.getClass().getName(player));
        }

        bool isGuard(const MWWorld::Ptr& ptr)
        {
            return ptr.getClass().isClass(ptr, "Guard");
        }

        bool isLocalActor(const MWWorld::Ptr& ptr)
        {
            return Main::get().getCellController()->isLocalActor(ptr);
        }

        void pursue(const MWWorld::Ptr& actor, const MWWorld::Ptr& criminal, int bounty)
        {
            // AiPursue gives up on a player without a bounty, whose packet may still be on its way
            MWMechanics::NpcStats& criminalStats = criminal.getClass().getNpcStats(criminal);
            if (criminalStats.getBounty() < bounty)
                criminalStats.setBounty(bounty);

            MWMechanics::CreatureStats& stats = actor.getClass().getCreatureStats(actor);
            stats.setAlarmed(true);
            sInvolved[actor.getCellRef().getRefNum()].insert(toNetObject(criminal).guid);
            MWMechanics::AiSequence& sequence = stats.getAiSequence();
            if (!sequence.isInPursuit(criminal) && !sequence.isInCombat(criminal))
                sequence.stack(MWMechanics::AiPursue(criminal), actor);
        }

        void committed(std::istream& data)
        {
            NetObjectId victimId;
            int type = 0;
            int canCommit = 0;
            if (!read(data, victimId) || !(data >> type >> canCommit))
                return;
            const MWWorld::Ptr victim = toPtr(victimId);
            if (victim.isEmpty() || !victim.getClass().isNpc())
                return;

            const auto offense = static_cast<MWBase::MechanicsManager::OffenseType>(type);
            if (offense != MWBase::MechanicsManager::OT_Assault && offense != MWBase::MechanicsManager::OT_Murder)
                return;
            // The same check as in MechanicsManager::actorKilled: with a crime id, the player attacked first
            if (offense == MWBase::MechanicsManager::OT_Murder && canCommit == 0
                && victim.getClass().getNpcStats(victim).getCrimeId() == -1)
                return;

            const MWWorld::Ptr player = getPlayer();
            const int before = player.getClass().getNpcStats(player).getBounty();
            const bool seen = MWBase::Environment::get().getMechanicsManager()->commitCrime(player, victim, offense);
            LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "Crime: I %s %s, %s; bounty %i -> %i",
                offense == MWBase::MechanicsManager::OT_Murder ? "murdered" : "assaulted", describe(victim).c_str(),
                seen ? "seen" : "unseen", before, player.getClass().getNpcStats(player).getBounty());
        }

        // In a conversation, perhaps with the guard, or in jail
        bool isArrestBlocked()
        {
            const MWBase::WindowManager* windowManager = MWBase::Environment::get().getWindowManager();
            return windowManager->containsMode(MWGui::GM_Dialogue) || windowManager->containsMode(MWGui::GM_Jail)
                || MWBase::Environment::get().getWorld()->isPlayerInJail();
        }

        void tryArrest(float dt)
        {
            if (!sPendingArrest)
                return;
            sPendingArrest->mTimeLeft -= dt;

            const MWWorld::Ptr player = getPlayer();
            const MWWorld::Ptr guard = toPtr(sPendingArrest->mGuard);
            if (sPendingArrest->mTimeLeft <= 0.f || guard.isEmpty() || !guard.getRefData().isEnabled()
                || guard.getClass().getCreatureStats(guard).isDead()
                || player.getClass().getCreatureStats(player).isDead()
                || player.getClass().getNpcStats(player).getBounty() <= 0
                || (guard.getRefData().getPosition().asVec3() - player.getRefData().getPosition().asVec3()).length()
                    > sArrestDistance)
            {
                sPendingArrest.reset();
                return;
            }

            if (isArrestBlocked())
                return;

            sPendingArrest.reset();
            LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "Crime: %s arrests me", describe(guard).c_str());
            // The dialogue filters for an arrest
            guard.getClass().getCreatureStats(guard).setAlarmed(true);
            // As in AiPursue
            Main::get().getLocalPlayer()->diedSinceArrestAttempt = false;
            Main::get().getLocalPlayer()->closeInventoryWindows();
            MWBase::Environment::get().getWindowManager()->pushGuiMode(MWGui::GM_Dialogue, guard);
        }

        // Whether the actor is after this player because of a crime that the player hasn't paid for
        bool isAboutCrime(const MWWorld::Ptr& actor, const MWWorld::Ptr& player)
        {
            if (player == getPlayer())
                return actor.getClass().isNpc()
                    && actor.getClass().getNpcStats(actor).getCrimeId()
                    > MWBase::Environment::get().getWorld()->getPlayer().getCrimeId();
            const auto involved = sInvolved.find(actor.getCellRef().getRefNum());
            return involved != sInvolved.end() && involved->second.contains(toNetObject(player).guid);
        }

        // Fight rating, whether alarmed, whether a crime victim, then for every opponent: whether it's a pursuit,
        // whether it's about a crime, and who. Empty without opponents
        std::string writeFights(const MWWorld::Ptr& actor)
        {
            MWMechanics::CreatureStats& stats = actor.getClass().getCreatureStats(actor);
            const MWMechanics::AiSequence& sequence = stats.getAiSequence();
            if (stats.isDead() || (!sequence.isInCombat() && !sequence.isInPursuit()))
                return {};

            const ESM::RefNum refNum = actor.getCellRef().getRefNum();
            std::ostringstream opponents;
            bool hasOpponents = false;
            for (const auto& package : sequence)
            {
                const bool pursuit = package->getTypeId() == MWMechanics::AiPackageTypeId::Pursue;
                if (!pursuit && package->getTypeId() != MWMechanics::AiPackageTypeId::Combat)
                    continue;
                const MWWorld::Ptr target = package->getTarget();
                if (target.isEmpty() || target.getClass().getCreatureStats(target).isDead())
                    continue;
                const NetObjectId id = toNetObject(target);
                if (id.kind == NetObjectId::NONE)
                    continue;
                const bool aboutCrime = id.kind == NetObjectId::PLAYER && isAboutCrime(actor, target);
                // This client's player has just paid, and the actor hasn't noticed yet
                if (target == getPlayer() && !aboutCrime && actor.getClass().isNpc()
                    && actor.getClass().getNpcStats(actor).getCrimeId() != -1)
                    continue;
                opponents << ' ' << (pursuit ? 1 : 0) << ' ' << (aboutCrime ? 1 : 0) << ' ';
                write(opponents, id);
                hasOpponents = true;
            }
            if (!hasOpponents)
                return {};

            std::ostringstream data;
            data << stats.getAiSetting(MWMechanics::AiSetting::Fight).getBase() << ' ' << (stats.isAlarmed() ? 1 : 0)
                 << ' ' << (sCrimeVictims.contains(refNum) ? 1 : 0) << opponents.str();
            return data.str();
        }

        void resumeFights(const MWWorld::Ptr& actor, const std::string& fights)
        {
            MWMechanics::CreatureStats& stats = actor.getClass().getCreatureStats(actor);
            std::istringstream data(fights);
            int fight = 0;
            int alarmed = 0;
            int crimeVictim = 0;
            if (stats.isDead() || !(data >> fight >> alarmed >> crimeVictim))
                return;

            MWMechanics::AiSequence& sequence = stats.getAiSequence();
            bool resumed = false;
            int pursuit = 0;
            int aboutCrime = 0;
            NetObjectId id;
            while (data >> pursuit >> aboutCrime && read(data, id))
            {
                const MWWorld::Ptr target = toPtr(id);
                if (target.isEmpty() || target == actor || !target.getClass().isActor()
                    || target.getClass().getCreatureStats(target).isDead())
                    continue;

                if (aboutCrime != 0 && id.kind == NetObjectId::PLAYER && target != getPlayer())
                    sInvolved[actor.getCellRef().getRefNum()].insert(id.guid);

                if (pursuit != 0)
                {
                    if (!sequence.isInPursuit(target) && !sequence.isInCombat(target))
                        sequence.stack(MWMechanics::AiPursue(target), actor);
                }
                else if (!sequence.isInCombat(target))
                {
                    sequence.stack(MWMechanics::AiCombat(target), actor);
                    // Stops the actor from ending combat if the opponent is unreachable
                    if (id.kind == NetObjectId::PLAYER)
                        stats.setHitAttemptActor(target.getCellRef().getRefNum());
                }
                resumed = true;
                LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "Crime: %s goes on %s %s", describe(actor).c_str(),
                    pursuit != 0 ? "to arrest" : "fighting",
                    id.kind == NetObjectId::PLAYER ? nameOf(target).c_str() : describe(target).c_str());
            }
            if (!resumed)
                return;

            stats.setAiSetting(MWMechanics::AiSetting::Fight, fight);
            if (alarmed != 0)
                stats.setAlarmed(true);
            if (crimeVictim != 0)
                CrimeSync::markCrimeVictim(actor);
        }

        void sendFights(float dt)
        {
            static float timer = 0.f;
            timer += dt;
            if (timer < sFightsInterval)
                return;

            for (const MWWorld::Ptr& actor : Main::get().getCellController()->getLocalActorPtrs())
            {
                const ESM::RefNum refNum = actor.getCellRef().getRefNum();
                std::string fights = writeFights(actor);
                const auto sent = sSentFights.find(refNum);
                if (fights.empty())
                {
                    if (sent == sSentFights.end())
                        continue;
                    send(sFights, actor, {}, LuaMessage::EFFECT);
                    sSentFights.erase(sent);
                    sCrimeVictims.erase(refNum);
                    continue;
                }
                if (sent != sSentFights.end())
                {
                    sent->second.mAge += timer;
                    if (sent->second.mData == fights && sent->second.mAge < sFightsRepeat)
                        continue;
                }
                send(sFights, actor, fights, LuaMessage::EFFECT);
                sSentFights[refNum] = SentFights{ std::move(fights), 0.f };
            }
            timer = 0.f;
        }

        void receiveFights(const LuaMessage& message)
        {
            const std::string key = message.target.toString();
            if (message.data.empty())
            {
                sKnownFights.erase(key);
                return;
            }
            const MWWorld::Ptr actor = toPtr(message.target);
            // The area has changed hands already, and this is the last word of the client that had it
            if (!actor.isEmpty() && isLocalActor(actor))
            {
                resumeFights(actor, message.data);
                return;
            }
            sKnownFights[key] = KnownFights{ message.data, std::chrono::steady_clock::now() };
        }

        void apply(const LuaMessage& message)
        {
            if (message.name == sFights)
            {
                receiveFights(message);
                return;
            }

            std::istringstream data(message.data);

            if (message.target.kind == NetObjectId::PLAYER)
            {
                if (message.target.guid != Main::get().getLocalPlayer()->guid.g)
                    return;
                if (message.name == sCommitted)
                    committed(data);
                else if (message.name == sArrest)
                {
                    PendingArrest arrest;
                    if (!read(data, arrest.mGuard))
                        return;
                    arrest.mTimeLeft = sArrestWait;
                    sPendingArrest = arrest;
                    tryArrest(0.f);
                }
                else if (message.name == sGuardAttacks)
                    MWBase::Environment::get().getMechanicsManager()->guardsJoinCombat(getPlayer());
                return;
            }

            // An order from a criminal's client
            NetObjectId criminalId;
            int value = 0;
            if (!read(data, criminalId) || !(data >> value) || criminalId.kind != NetObjectId::PLAYER)
                return;
            const MWWorld::Ptr actor = toPtr(message.target);
            const MWWorld::Ptr criminal = toPtr(criminalId);
            if (actor.isEmpty() || criminal.isEmpty() || !actor.getClass().isActor() || !isLocalActor(actor)
                || actor.getClass().getCreatureStats(actor).isDead())
            {
                LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "Crime: can't carry out %s for %s", message.name.c_str(),
                    message.target.toString().c_str());
                return;
            }

            if (message.name == sPursue)
            {
                LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "Crime: %s goes to arrest %s, whose bounty is %i",
                    describe(actor).c_str(), nameOf(criminal).c_str(), value);
                pursue(actor, criminal, value);
            }
            else if (message.name == sAttack)
            {
                LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "Crime: %s attacks %s", describe(actor).c_str(),
                    nameOf(criminal).c_str());
                MWMechanics::CreatureStats& stats = actor.getClass().getCreatureStats(actor);
                if (value >= 0)
                    stats.setAiSetting(MWMechanics::AiSetting::Fight, value);
                stats.setAlarmed(true);
                stats.getAiSequence().stopPursuit(criminal);
                sInvolved[actor.getCellRef().getRefNum()].insert(criminalId.guid);
                MWBase::MechanicsManager* mechanics = MWBase::Environment::get().getMechanicsManager();
                mechanics->startCombat(actor, criminal, nullptr);
                // Stops the actor from ending combat if the player is unreachable
                stats.setHitAttemptActor(criminal.getCellRef().getRefNum());
                if (isGuard(actor))
                    mechanics->guardsJoinCombat(criminal);
            }
        }
    }

    bool CrimeSync::isRemoteActor(const MWWorld::Ptr& ptr)
    {
        return Main::isInitialized() && !ptr.isEmpty() && Main::get().getCellController()->isDedicatedActor(ptr);
    }

    void CrimeSync::attacked(const MWWorld::Ptr& victim, const MWWorld::Ptr& criminal)
    {
        LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "Crime: %s assaulted %s", nameOf(criminal).c_str(),
            describe(victim).c_str());

        sInvolved[victim.getCellRef().getRefNum()].insert(toNetObject(criminal).guid);
        markCrimeVictim(victim);

        // A guard arrests whoever attacks them instead of fighting back. The other client will say so too, but the
        // guard has to know before they decide to fight
        MWMechanics::CreatureStats& stats = victim.getClass().getCreatureStats(victim);
        if (isGuard(victim) && stats.getAiSetting(MWMechanics::AiSetting::Alarm).getBase() >= 100)
        {
            const int bounty = MWBase::Environment::get()
                                   .getESMStore()
                                   ->get<ESM::GameSetting>()
                                   .find("iCrimeAttack")
                                   ->mValue.getInteger();
            pursue(victim, criminal, bounty);
        }

        std::ostringstream data;
        write(data, toNetObject(victim));
        data << static_cast<int>(MWBase::MechanicsManager::OT_Assault) << ' ' << 1;
        send(sCommitted, criminal, data.str());
    }

    void CrimeSync::killed(const MWWorld::Ptr& victim, const MWWorld::Ptr& criminal, bool canCommit)
    {
        LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "Crime: %s killed %s", nameOf(criminal).c_str(),
            describe(victim).c_str());

        std::ostringstream data;
        write(data, toNetObject(victim));
        data << static_cast<int>(MWBase::MechanicsManager::OT_Murder) << ' ' << (canCommit ? 1 : 0);
        send(sCommitted, criminal, data.str());
    }

    void CrimeSync::arrest(const MWWorld::Ptr& guard, const MWWorld::Ptr& criminal)
    {
        LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "Crime: %s reached %s to arrest them", describe(guard).c_str(),
            nameOf(criminal).c_str());

        std::ostringstream data;
        write(data, toNetObject(guard));
        send(sArrest, criminal, data.str());
    }

    void CrimeSync::guardAttacks(const MWWorld::Ptr& criminal)
    {
        const NetObjectId id = toNetObject(criminal);
        if (!isRepeated("guards " + id.toString(), std::chrono::seconds(2)))
            send(sGuardAttacks, criminal, std::string());
    }

    bool CrimeSync::looksForPlayer(const MWWorld::Ptr& guard)
    {
        const MWWorld::Ptr player = getPlayer();
        if (guard.getClass().getCreatureStats(guard).isDead() || player.getClass().getCreatureStats(player).isDead()
            || isArrestBlocked() || sPendingArrest)
            return false;
        return !isRepeated("look " + toNetObject(guard).toString(), std::chrono::seconds(5));
    }

    void CrimeSync::orderPursuit(const MWWorld::Ptr& actor, int bounty)
    {
        if (isRepeated("pursue " + toNetObject(actor).toString(), std::chrono::seconds(4)))
            return;
        std::ostringstream data;
        write(data, toNetObject(getPlayer()));
        data << bounty;
        send(sPursue, actor, data.str());
    }

    void CrimeSync::orderCombat(const MWWorld::Ptr& actor, int fight)
    {
        const NetObjectId id = toNetObject(actor);
        // Resisting an arrest
        if (sPendingArrest && sPendingArrest->mGuard == id)
            sPendingArrest.reset();

        if (isRepeated("attack " + id.toString(), std::chrono::seconds(2)))
            return;
        std::ostringstream data;
        write(data, toNetObject(getPlayer()));
        data << fight;
        send(sAttack, actor, data.str());
    }

    void CrimeSync::markCrimeVictim(const MWWorld::Ptr& victim)
    {
        sCrimeVictims.insert(victim.getCellRef().getRefNum());
    }

    bool CrimeSync::isCrimeVictim(const MWWorld::Ptr& victim)
    {
        if (!Main::isInitialized())
            return false;
        const MWMechanics::AiSequence& sequence = victim.getClass().getCreatureStats(victim).getAiSequence();
        if (!sequence.isInCombat())
            return false;
        if (sCrimeVictims.contains(victim.getCellRef().getRefNum()))
            return true;

        // Guards and witnesses who fight a criminal
        for (const auto& package : sequence)
        {
            if (package->getTypeId() != MWMechanics::AiPackageTypeId::Combat)
                continue;
            const MWWorld::Ptr target = package->getTarget();
            if (!target.isEmpty() && (target == getPlayer() || PlayerList::isDedicatedPlayer(target))
                && isAboutCrime(victim, target))
                return true;
        }
        return false;
    }

    void CrimeSync::letGo(const MWWorld::Ptr& actor, const MWWorld::Ptr& player)
    {
        MWMechanics::CreatureStats& stats = actor.getClass().getCreatureStats(actor);
        MWMechanics::AiSequence& sequence = stats.getAiSequence();
        sequence.stopPursuit(player);
        sequence.stopCombat(std::vector<MWWorld::Ptr>{ player });
        if (stats.getHitAttemptActor() == player.getCellRef().getRefNum())
            stats.setHitAttemptActor({});

        // As in Actors::updateCrimePursuit. Otherwise the actor would start again with this player; fights that are
        // going on don't depend on the rating
        stats.setAiSetting(MWMechanics::AiSetting::Fight, actor.getClass().getBaseFightRating(actor));

        // Others who did something to this actor still have to answer for it
        if (sequence.isInCombat() || sequence.isInPursuit())
            return;

        stats.setAttacked(false);
        stats.setAlarmed(false);
        sCrimeVictims.erase(actor.getCellRef().getRefNum());
    }

    void CrimeSync::handOver(const MWWorld::Ptr& actor)
    {
        if (actor.isEmpty() || !Main::isInitialized())
            return;

        const ESM::RefNum refNum = actor.getCellRef().getRefNum();
        const std::string fights = writeFights(actor);
        const std::string key = toNetObject(actor).toString();
        if (!fights.empty() && actor.isInCell())
        {
            send(sFights, actor, fights, LuaMessage::EFFECT);
            // This client may be the next one too, such as when the actor runs into an area nobody controls yet
            sKnownFights[key] = KnownFights{ fights, std::chrono::steady_clock::now() };
        }
        else
            sKnownFights.erase(key);
        sSentFights.erase(refNum);
        sInvolved.erase(refNum);
        sCrimeVictims.erase(refNum);

        // It isn't known here when these end, so don't go on with them if the actor comes back
        MWMechanics::AiSequence& sequence = actor.getClass().getCreatureStats(actor).getAiSequence();
        sequence.stopCombat();
        sequence.stopPursuit();
    }

    bool CrimeSync::isRemoteActorFighting(const MWWorld::Ptr& actor, const MWWorld::Ptr& target)
    {
        if (sKnownFights.empty())
            return false;
        const auto it = sKnownFights.find(toNetObject(actor).toString());
        // Fights are repeated every few seconds while they last
        if (it == sKnownFights.end()
            || std::chrono::steady_clock::now() - it->second.mTime
                > std::chrono::seconds(static_cast<int>(sFightsRepeat * 3)))
            return false;

        const NetObjectId targetId = toNetObject(target);
        std::istringstream data(it->second.mData);
        int fight = 0;
        int alarmed = 0;
        int crimeVictim = 0;
        if (!(data >> fight >> alarmed >> crimeVictim))
            return false;
        int pursuit = 0;
        int aboutCrime = 0;
        NetObjectId id;
        while (data >> pursuit >> aboutCrime && read(data, id))
        {
            if (id == targetId)
                return true;
        }
        return false;
    }

    void CrimeSync::takeOver(const MWWorld::Ptr& actor)
    {
        if (sKnownFights.empty())
            return;
        const auto it = sKnownFights.find(toNetObject(actor).toString());
        if (it == sKnownFights.end())
            return;
        const KnownFights known = std::move(it->second);
        sKnownFights.erase(it);
        if (std::chrono::steady_clock::now() - known.mTime <= sFightsValid)
            resumeFights(actor, known.mData);
    }

    void CrimeSync::forgive(const MWWorld::Ptr& criminal)
    {
        if (criminal.isEmpty())
            return;

        const std::uint64_t guid = toNetObject(criminal).guid;
        for (auto it = sInvolved.begin(); it != sInvolved.end();)
        {
            if (it->second.erase(guid) == 0)
            {
                ++it;
                continue;
            }

            const MWWorld::Ptr actor = MWBase::Environment::get().getWorldModel()->getPtr(it->first);
            if (it->second.empty())
                it = sInvolved.erase(it);
            else
                ++it;
            if (actor.isEmpty() || !isLocalActor(actor) || actor.getClass().getCreatureStats(actor).isDead())
                continue;

            letGo(actor, criminal);
            LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "Crime: %s lets go of %s", describe(actor).c_str(),
                nameOf(criminal).c_str());
        }
    }

    bool CrimeSync::receive(const LuaMessage& message)
    {
        if (!std::string_view(message.name).starts_with(sPrefix))
            return false;
        // This runs on the thread of the Lua scripts
        LuaWorldSync::post([message] { apply(message); });
        return true;
    }

    void CrimeSync::update(float dt)
    {
        tryArrest(dt);
        sendFights(dt);
    }
}
