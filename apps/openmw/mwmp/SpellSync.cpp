#include "SpellSync.hpp"

#include <iomanip>
#include <sstream>
#include <string>
#include <string_view>

#include <components/esm3/loadmgef.hpp>
#include <components/esm3/loadstat.hpp>
#include <components/misc/resourcehelpers.hpp>
#include <components/openmw-mp/Base/BaseWorldstate.hpp>
#include <components/openmw-mp/TimedLog.hpp>
#include <components/openmw-mp/Utils.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwbase/world.hpp"
#include "../mwmechanics/activespells.hpp"
#include "../mwmechanics/creaturestats.hpp"
#include "../mwrender/animation.hpp"
#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/esmstore.hpp"
#include "../mwworld/worldmodel.hpp"

#include "LuaSync.hpp"
#include "LuaWorldSync.hpp"
#include "Main.hpp"
#include "MechanicsHelper.hpp"

namespace mwmp
{
    namespace
    {
        constexpr std::string_view sPrefix = "Spell.";
        constexpr std::string_view sReflected = "Spell.reflected";
        constexpr std::string_view sResisted = "Spell.resisted";

        constexpr std::size_t sMaxEffects = 100;

        NetObjectId toNetObject(const MWWorld::Ptr& ptr)
        {
            return LuaSync::get().toNetObject(ptr.getCellRef().getRefNum());
        }

        MWWorld::Ptr toPtr(const NetObjectId& id)
        {
            const ESM::RefNum refNum = LuaSync::get().toLocalObject(id);
            return refNum.isSet() ? MWBase::Environment::get().getWorldModel()->getPtr(refNum) : MWWorld::Ptr();
        }

        // To the client that simulates the caster
        void send(std::string_view name, const MWWorld::Ptr& caster, std::string data)
        {
            LuaMessage message;
            message.kind = LuaMessage::REMOTE_CALL;
            message.name = name;
            message.target = toNetObject(caster);
            if (message.target.kind == NetObjectId::NONE)
                return;
            if (caster.isInCell() && !caster.getCell()->getCell()->isEsm4())
                message.cell = caster.getCell()->getCell()->getEsm3().getShortDescription();
            message.data = std::move(data);
            LuaSync::get().queue(std::move(message));
        }

        std::string toText(const ESM::RefId& id)
        {
            return id.empty() ? std::string() : id.serializeText();
        }

        bool hasEffect(const ESM::RefId& id)
        {
            return !id.empty()
                && MWBase::Environment::get().getESMStore()->get<ESM::MagicEffect>().search(id) != nullptr;
        }

        void logDropped(const ESM::RefId& effect, const ESM::RefId& source)
        {
            LOG_MESSAGE_SIMPLE(TimedLog::LOG_WARN, "Leaving out effect \"%s\" of %s, which this game doesn't have",
                toText(effect).c_str(), source.toDebugString().c_str());
        }

        void applyReflected(const MWWorld::Ptr& caster, std::istream& data)
        {
            NetObjectId targetId;
            int kind = 0;
            std::string spellId;
            ESM::ActiveSpells::ActiveSpellParams params{};
            bool stackable = false;
            bool byTarget = false;
            std::size_t count = 0;
            if (!(data >> kind >> targetId.refNumIndex >> targetId.contentFile >> targetId.mpNum >> targetId.guid
                    >> std::quoted(spellId) >> std::quoted(params.mDisplayName) >> stackable >> byTarget >> count)
                || kind <= NetObjectId::NONE || kind > NetObjectId::PLAYER || count > sMaxEffects)
                return;
            targetId.kind = static_cast<NetObjectId::Kind>(kind);

            for (std::size_t i = 0; i < count; ++i)
            {
                std::string effectId;
                std::string arg;
                ESM::ActiveEffect effect{};
                if (!(data >> std::quoted(effectId) >> std::quoted(arg) >> effect.mMinMagnitude >> effect.mMaxMagnitude
                        >> effect.mDuration >> effect.mTimeLeft >> effect.mEffectIndex))
                    return;
                effect.mEffectId = Utils::toRefId(effectId);
                effect.mArg = Utils::toRefId(arg);
                effect.mFlags
                    = ESM::ActiveEffect::Flag_Ignore_Reflect | ESM::ActiveEffect::Flag_Ignore_SpellAbsorption;
                params.mEffects.push_back(std::move(effect));
            }

            params.mSourceSpellId = Utils::toRefId(spellId);
            SpellSync::dropUnknownEffects(params.mEffects, params.mSourceSpellId);

            const MWWorld::Ptr target = toPtr(targetId);
            if (!target.isEmpty())
                SpellSync::playReflectEffect(target);
            if (params.mEffects.empty())
                return;

            const MWWorld::Ptr& newCaster = byTarget ? target : caster;
            if (!newCaster.isEmpty())
                params.mCaster = newCaster.getCellRef().getRefNum();
            params.mFlags = static_cast<ESM::ActiveSpells::Flags>(
                ESM::ActiveSpells::Flag_Temporary | (stackable ? ESM::ActiveSpells::Flag_Stackable : 0));
            params.mWorsenings = -1;
            caster.getClass().getCreatureStats(caster).getActiveSpells().addReflectedMultiplayerSpell(params);
        }

        void apply(const LuaMessage& message)
        {
            const MWWorld::Ptr caster = toPtr(message.target);
            // Another client may have taken over the actor since
            if (caster.isEmpty() || !caster.getClass().isActor() || MechanicsHelper::isNetworkDriven(caster))
                return;

            if (message.name == sReflected)
            {
                std::istringstream data(message.data);
                applyReflected(caster, data);
            }
            else if (message.name == sResisted && caster == MWBase::Environment::get().getWorld()->getPlayerPtr())
                MWBase::Environment::get().getWindowManager()->messageBox("#{sMagicTargetResisted}");
        }
    }

    void SpellSync::sendReflected(const MWWorld::Ptr& target, const MWWorld::Ptr& caster,
        const ESM::ActiveSpells::ActiveSpellParams& reflected)
    {
        const NetObjectId targetId = toNetObject(target);
        if (targetId.kind == NetObjectId::NONE || reflected.mEffects.size() > sMaxEffects)
            return;

        std::ostringstream data;
        data << std::setprecision(9) << static_cast<int>(targetId.kind) << ' ' << targetId.refNumIndex << ' '
             << targetId.contentFile << ' ' << targetId.mpNum << ' ' << targetId.guid << ' '
             << std::quoted(toText(reflected.mSourceSpellId)) << ' ' << std::quoted(reflected.mDisplayName) << ' '
             << ((reflected.mFlags & ESM::ActiveSpells::Flag_Stackable) != 0) << ' '
             << (reflected.mCaster == target.getCellRef().getRefNum()) << ' ' << reflected.mEffects.size();
        for (const ESM::ActiveEffect& effect : reflected.mEffects)
        {
            const ESM::RefId* arg = std::get_if<ESM::RefId>(&effect.mArg);
            data << ' ' << std::quoted(toText(effect.mEffectId)) << ' '
                 << std::quoted(arg != nullptr ? toText(*arg) : std::string()) << ' ' << effect.mMinMagnitude << ' '
                 << effect.mMaxMagnitude << ' ' << effect.mDuration << ' ' << effect.mTimeLeft << ' '
                 << effect.mEffectIndex;
        }
        send(sReflected, caster, data.str());
    }

    void SpellSync::sendResisted(const MWWorld::Ptr& caster)
    {
        send(sResisted, caster, {});
    }

    void SpellSync::playReflectEffect(const MWWorld::Ptr& target)
    {
        const ESM::Static* reflectStatic = MWBase::Environment::get().getESMStore()->get<ESM::Static>().find(
            ESM::RefId::stringRefId("VFX_Reflect"));
        MWRender::Animation* animation = MWBase::Environment::get().getWorld()->getAnimation(target);
        if (animation && !reflectStatic->mModel.empty())
        {
            const VFS::Path::Normalized reflectStaticModel
                = Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(reflectStatic->mModel));
            animation->addEffect(reflectStaticModel, ESM::MagicEffect::Reflect.getValue(), false);
        }
    }

    void SpellSync::dropUnknownEffects(std::vector<ESM::ActiveEffect>& effects, const ESM::RefId& spellId)
    {
        std::erase_if(effects, [&](const ESM::ActiveEffect& effect) {
            if (hasEffect(effect.mEffectId))
                return false;
            logDropped(effect.mEffectId, spellId);
            return true;
        });
    }

    void SpellSync::dropUnknownEffects(ESM::EffectList& effects, const ESM::RefId& recordId)
    {
        const std::size_t removed = std::erase_if(effects.mList, [&](const ESM::IndexedENAMstruct& effect) {
            if (hasEffect(effect.mData.mEffectID))
                return false;
            logDropped(effect.mData.mEffectID, recordId);
            return true;
        });
        if (removed != 0)
            effects.updateIndexes();
    }

    bool SpellSync::receive(const LuaMessage& message)
    {
        if (!std::string_view(message.name).starts_with(sPrefix))
            return false;
        // This runs on the thread of the Lua scripts
        LuaWorldSync::post([message] { apply(message); });
        return true;
    }
}
