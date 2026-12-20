#ifndef OPENMW_CELLCONTROLLER_HPP
#define OPENMW_CELLCONTROLLER_HPP

#include "Cell.hpp"
#include "ActorList.hpp"
#include "LocalActor.hpp"
#include "DedicatedActor.hpp"
#include "../mwworld/cellstore.hpp"

namespace mwmp
{
    class CellController
    {
    public:

        CellController();
        virtual ~CellController();

        void updateLocal(bool forceUpdate);
        void updateDedicated(float dt);

        void initializeCell(const ESM::Cell& cell);
        void uninitializeCell(const ESM::Cell& cell);
        void uninitializeCells();

        void readPositions(mwmp::ActorList& actorList);
        void readAnimFlags(mwmp::ActorList& actorList);
        void readAnimPlay(mwmp::ActorList& actorList);
        void readStatsDynamic(mwmp::ActorList& actorList);
        void readDeath(mwmp::ActorList& actorList);
        void readEquipment(mwmp::ActorList& actorList);
        void readSpeech(mwmp::ActorList& actorList);
        void readSpellsActive(mwmp::ActorList& actorList);
        void readAi(mwmp::ActorList& actorList);
        void readAttack(mwmp::ActorList& actorList);
        void readCast(mwmp::ActorList& actorList);
        void readCellChange(mwmp::ActorList& actorList);

        bool hasQueuedDeathState(MWWorld::Ptr ptr);
        unsigned int getQueuedDeathState(MWWorld::Ptr ptr);
        void clearQueuedDeathState(MWWorld::Ptr ptr);
        void setQueuedDeathState(MWWorld::Ptr ptr, unsigned int deathState);

        void setLocalActorRecord(std::string actorIndex, std::string cellIndex);
        std::vector<MWWorld::Ptr> getLocalActorPtrs() const;
        void removeLocalActorRecord(std::string actorIndex);
        
        bool isLocalActor(MWWorld::Ptr ptr);
        bool isLocalActor(int refNum, int mpNum);
        virtual LocalActor *getLocalActor(MWWorld::Ptr ptr);
        virtual LocalActor *getLocalActor(int refNum, int mpNum);

        void setDedicatedActorRecord(std::string actorIndex, std::string cellIndex);
        void removeDedicatedActorRecord(std::string actorIndex);
        
        bool isDedicatedActor(MWWorld::Ptr ptr);
        bool isDedicatedActor(int refNum, int mpNum);
        virtual DedicatedActor *getDedicatedActor(MWWorld::Ptr ptr);
        virtual DedicatedActor *getDedicatedActor(int refNum, int mpNum);

        std::string generateMapIndex(int refNumindex, int mpNum);
        std::string generateMapIndex(MWWorld::Ptr ptr);
        std::string generateMapIndex(mwmp::BaseActor baseActor);

        bool hasLocalAuthority(const ESM::Cell& cell);
        // Whether the server has named a client as the cell's authority (this one or another)
        bool hasKnownAuthority(const ESM::Cell& cell);
        bool isInitializedCell(const std::string& cellDescription);
        bool isInitializedCell(const ESM::Cell& cell);
        bool isActiveWorldCell(const ESM::Cell& cell);
        virtual Cell *getCell(const ESM::Cell& cell);

        virtual MWWorld::CellStore *getCellStore(const ESM::Cell& cell);

        static bool isSameCell(const ESM::Cell& cell, const ESM::Cell& otherCell);

        // The cell a door leading to destCell should lead to, following the server's destination overrides
        static ESM::RefId getDestinationOverride(const ESM::RefId& destCell);

        /*
            OpenMW 0.49+ wraps cells in MWWorld::Cell, which can also be an ESM4 cell; those are never synchronized
        */
        static bool isSameCell(const ESM::Cell& cell, const MWWorld::CellStore& cellStore);

        /*
            Returns false if ptr is a DedicatedPlayer or DedicatedActor whose last received cell is not cellStore,
            meaning that the engine should not move it there
        */
        static bool isSameCell(const MWWorld::Ptr& ptr, const MWWorld::CellStore& cellStore);

        /*
            Update the Ptrs of LocalActors, DedicatedPlayers and DedicatedActors after the engine moved them
        */
        static void updateMultiplayerPtr(const MWWorld::Ptr& oldPtr, const MWWorld::Ptr& newPtr);

        int getCellSize() const;

    private:
        static std::map<std::string, mwmp::Cell *> cellsInitialized;
        static std::map<std::string, std::string> localActorsToCells;
        static std::map<std::string, std::string> dedicatedActorsToCells;
        static std::map<std::string, unsigned int> queuedDeathStates;
    };
}

#endif //OPENMW_CELLCONTROLLER_HPP
