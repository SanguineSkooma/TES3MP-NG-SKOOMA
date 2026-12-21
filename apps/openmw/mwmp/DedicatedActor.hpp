#ifndef OPENMW_DEDICATEDACTOR_HPP
#define OPENMW_DEDICATEDACTOR_HPP

#include <components/openmw-mp/Base/BaseActor.hpp>
#include "../mwmechanics/aisequence.hpp"
#include "../mwworld/manualref.hpp"
#include "../mwworld/containerstore.hpp"

namespace mwmp
{
    class DedicatedActor : public BaseActor
    {
    public:

        DedicatedActor();
        virtual ~DedicatedActor();

        void update(float dt);
        void move(float dt);
        void setCell(MWWorld::CellStore *cellStore);
        void setMovementSettings();
        void setPosition();
        void setAnimFlags();
        void setStatsDynamic();
        void setEquipment(bool silent = false);
        bool hasReceivedEquipment() const { return hasReceivedInitialEquipment; }
        void setAi();
        void playAnimation();
        void playSound();

        // An item with this id that isn't worn, preferably in this condition
        MWWorld::ContainerStoreIterator findItem(const std::string& itemId, int charge);
        void equipItem(int slot, const MWWorld::ContainerStoreIterator& item, int charge, bool noSound = false);

        void addSpellsActive();
        void removeSpellsActive();
        void setSpellsActive();

        MWWorld::Ptr getPtr();
        // Starts the AI package an ActorAI packet describes on an actor (tes3mp addition)
        static void applyAiPackage(const MWWorld::Ptr& ptr, const BaseActor& actor);
        void setPtr(const MWWorld::Ptr& newPtr);
        void reloadPtr();

    private:
        MWWorld::Ptr ptr;

        bool hasReceivedInitialEquipment;
        bool hasChangedCell;
    };
}

#endif //OPENMW_DEDICATEDACTOR_HPP
