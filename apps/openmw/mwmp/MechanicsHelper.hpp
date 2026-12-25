#ifndef OPENMW_MECHANICSHELPER_HPP
#define OPENMW_MECHANICSHELPER_HPP

#include <components/openmw-mp/Base/BaseStructs.hpp>

#include "../mwworld/containerstore.hpp"

#include <osg/Vec3f>


namespace ESM
{
    class RefId;
    struct NpcStats;
}

namespace MechanicsHelper
{
    osg::Vec3f getLinearInterpolation(osg::Vec3f start, osg::Vec3f end, float percent);
    ESM::Position getPositionFromVector(osg::Vec3f vector);

    void spawnLeveledCreatures(MWWorld::CellStore* cellStore);

    bool isUsingRangedWeapon(const MWWorld::Ptr& ptr);

    // Whether a skill can be taken from a player's data: one added by a mod may be missing there, or from this game
    bool isSharedSkill(const ESM::RefId& skillId, const ESM::NpcStats& npcStats);

    mwmp::Attack *getLocalAttack(const MWWorld::Ptr& ptr);
    mwmp::Attack *getDedicatedAttack(const MWWorld::Ptr& ptr);

    mwmp::Cast *getLocalCast(const MWWorld::Ptr& ptr);
    mwmp::Cast *getDedicatedCast(const MWWorld::Ptr& ptr);

    MWWorld::Ptr getPlayerPtr(const mwmp::Target& target);
    ESM::RefNum getActorId(const mwmp::Target& target);

    mwmp::Item getItem(const MWWorld::Ptr& itemPtr, int count);
    mwmp::Target getTarget(const MWWorld::Ptr& ptr);
    void clearTarget(mwmp::Target& target);
    bool isEmptyTarget(const mwmp::Target& target);

    void assignAttackTarget(mwmp::Attack* attack, const MWWorld::Ptr& target);
    void resetAttack(mwmp::Attack* attack);
    void resetCast(mwmp::Cast* cast);
    // tes3mp addition: the actor a local cast is aimed at (touch spells hit it), sent with the cast
    void assignCastTarget(mwmp::Cast* cast, const MWWorld::Ptr& target);
    // tes3mp addition: the target a received cast had on its caster's client. World::castSpell uses it for that
    // caster instead of guessing from where the caster faces here, which differs slightly on every client.
    void setReceivedCastTarget(const MWWorld::Ptr& caster, const MWWorld::Ptr& target);
    MWWorld::Ptr takeReceivedCastTarget(const MWWorld::Ptr& caster);

    // See whether playerChecked belongs to playerWithTeam's team
    // Note: This is not supposed to also check if playerWithTeam is on playerChecked's
    //       team, because it should technically be possible to be allied to someone
    //       who isn't mutually allied to you
    bool isTeamMember(const MWWorld::Ptr& playerChecked, const MWWorld::Ptr& playerWithTeam);

    // Whether this actor is simulated by another client: a DedicatedPlayer or a DedicatedActor
    bool isNetworkDriven(const MWWorld::Ptr& ptr);

    // Asks the server to lock (lockLevel > 0) or unlock (0) an object
    void sendObjectLock(const MWWorld::Ptr& ptr, int lockLevel);

    // Asks the server to set a merchant's gold pool
    void sendGoldPool(const MWWorld::Ptr& merchant, int goldPool);

    // Lets other players hear a sound made by this object
    void sendSound(const MWWorld::Ptr& ptr, const std::string& soundId);

    // Hits by the LocalPlayer or LocalActors: the Attack being prepared for sending, with its target and hit position
    // recorded, or nullptr if the attacker isn't local
    mwmp::Attack* beginLocalHit(const MWWorld::Ptr& attacker, const MWWorld::Ptr& victim, const osg::Vec3f& hitPosition,
        bool ranged);
    // Marks a local hit as finished, so it gets sent
    void finishLocalHit(mwmp::Attack* attack, bool success, float damage);

    // Projectile origins of attacks and casts
    void setProjectileOrigin(mwmp::ProjectileOrigin& origin, const osg::Vec3f& pos, const osg::Quat& orient);
    void getProjectileOrigin(const mwmp::ProjectileOrigin& origin, osg::Vec3f& pos, osg::Quat& orient);
    void syncProjectileOrigin(const MWWorld::Ptr& actor, mwmp::Attack* localAttack, osg::Vec3f& pos, osg::Quat& orient);

    bool getSpellSuccess(const ESM::RefId& spellId, const MWWorld::Ptr& caster);

    void processAttack(mwmp::Attack attack, const MWWorld::Ptr& attacker);
    void processCast(mwmp::Cast cast, const MWWorld::Ptr& caster);

    void createSpellGfx(const MWWorld::Ptr& targetPtr, const std::vector<ESM::ActiveEffect>& mEffects);

    bool isStackingSpell(const ESM::RefId& id);
    bool isStackingSpell(const std::string& id);
    bool doesEffectListContainEffect(const ESM::EffectList& effectList, const ESM::RefId& effectId,
        const ESM::RefId& attributeId = {}, const ESM::RefId& skillId = {});
    void unequipItemsByEffect(const MWWorld::Ptr& ptr, short enchantmentType, const ESM::RefId& effectId,
        const ESM::RefId& attributeId = {}, const ESM::RefId& skillId = {});


    MWWorld::Ptr getItemPtrFromStore(const mwmp::Item& item, MWWorld::ContainerStore& store);
}


#endif //OPENMW_MECHANICSHELPER_HPP
