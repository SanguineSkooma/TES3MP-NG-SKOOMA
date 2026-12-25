#include "PacketPlayerSkill.hpp"

#include <components/esm3/loadskil.hpp>
#include <components/openmw-mp/NetworkMessages.hpp>
#include <components/openmw-mp/Utils.hpp>
#include <components/esm3/creaturestats.hpp>

using namespace mwmp;

PacketPlayerSkill::PacketPlayerSkill(RakNet::RakPeerInterface *peer) : PlayerPacket(peer)
{
    packetID = ID_PLAYER_SKILL;
}

void PacketPlayerSkill::Packet(RakNet::BitStream *newBitstream, bool send)
{
    PlayerPacket::Packet(newBitstream, send);

    RW(player->exchangeFullInfo, send);

    // A skill added by a mod is followed by its id, as its index is only valid in this process
    auto rwSkill = [&](uint8_t &index) {
        RW(index, send);
        ESM::RefId id = ::Utils::getSkillId(index);
        if (index >= ESM::Skill::Length)
        {
            RW(id, send);
            const int localIndex = ::Utils::registerSkill(id);
            if (localIndex < ESM::Skill::Length)
                return false;
            index = static_cast<uint8_t>(localIndex);
        }
        return RW(player->npcStats.mSkills[id], send);
    };

    if (player->exchangeFullInfo)
    {
        for (int i = 0; i < ESM::Skill::Length; ++i)
            RW(player->npcStats.mSkills[ESM::Skill::indexToRefId(i)], send);

        std::vector<uint8_t> modSkills;
        for (int i = ESM::Skill::Length; send && i < ::Utils::getSkillCount(); ++i)
        {
            if (player->npcStats.mSkills.contains(::Utils::getSkillId(i)))
                modSkills.push_back(static_cast<uint8_t>(i));
        }
        uint8_t count = static_cast<uint8_t>(modSkills.size());
        RW(count, send);
        modSkills.resize(count);
        for (uint8_t &index : modSkills)
        {
            if (!rwSkill(index))
            {
                packetValid = false;
                return;
            }
        }
    }
    else
    {
        uint32_t count;

        if (send)
            count = static_cast<uint32_t>(player->skillIndexChanges.size());

        RW(count, send);

        if (!send)
        {
            player->skillIndexChanges.clear();
            player->skillIndexChanges.resize(count);
        }

        for (auto &&skillId : player->skillIndexChanges)
        {
            if (!rwSkill(skillId))
            {
                packetValid = false;
                return;
            }
        }
    }
}
