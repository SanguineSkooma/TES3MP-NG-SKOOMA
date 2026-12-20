#ifndef OPENMW_PROCESSORPLAYERBOUNTY_HPP
#define OPENMW_PROCESSORPLAYERBOUNTY_HPP

#include "../PlayerProcessor.hpp"
#include "../../CrimeSync.hpp"

namespace mwmp
{
    class ProcessorPlayerBounty final: public PlayerProcessor
    {
    public:
        ProcessorPlayerBounty()
        {
            BPP_INIT(ID_PLAYER_BOUNTY)
        }

        virtual void Do(PlayerPacket &packet, BasePlayer *player)
        {
            if (isLocal())
            {
                if (isRequest())
                    static_cast<LocalPlayer *>(player)->updateBounty(true);
                else
                    static_cast<LocalPlayer *>(player)->setBounty();
            }
            else if (player != 0)
            {
                MWWorld::Ptr ptrPlayer =  static_cast<DedicatedPlayer *>(player)->getPtr();
                MWMechanics::NpcStats *ptrNpcStats = &ptrPlayer.getClass().getNpcStats(ptrPlayer);

                const int previousBounty = ptrNpcStats->getBounty();
                ptrNpcStats->setBounty(player->npcStats.mBounty);

                // They paid it, or went to jail
                if (previousBounty > 0 && player->npcStats.mBounty <= 0)
                    CrimeSync::forgive(ptrPlayer);
            }
        }
    };
}

#endif //OPENMW_PROCESSORPLAYERBOUNTY_HPP
