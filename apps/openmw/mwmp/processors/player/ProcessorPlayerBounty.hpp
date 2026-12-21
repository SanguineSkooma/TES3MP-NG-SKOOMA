#ifndef OPENMW_PROCESSORPLAYERBOUNTY_HPP
#define OPENMW_PROCESSORPLAYERBOUNTY_HPP

#include "../PlayerProcessor.hpp"
#include "../../CrimeSync.hpp"
#include "../../../mwbase/environment.hpp"
#include "../../../mwbase/world.hpp"
#include "../../../mwmechanics/npcstats.hpp"
#include "../../../mwworld/class.hpp"
#include "../../../mwworld/player.hpp"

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
                {
                    MWWorld::Ptr ptrPlayer = MWBase::Environment::get().getWorld()->getPlayerPtr();
                    const int previousBounty = ptrPlayer.getClass().getNpcStats(ptrPlayer).getBounty();
                    static_cast<LocalPlayer *>(player)->setBounty();

                    // The server has cleared it, for example after dying: the crimes are settled, as if it was paid
                    if (previousBounty > 0 && player->npcStats.mBounty <= 0)
                    {
                        MWBase::Environment::get().getWorld()->getPlayer().recordCrimeId();
                        CrimeSync::forgive(ptrPlayer);
                    }
                }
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
