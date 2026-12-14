#include "companionitemmodel.hpp"

#include "../mwworld/class.hpp"

#include "../mwmp/LuaWorldSync.hpp" // tes3mp addition

namespace
{

    void modifyProfit(const MWWorld::Ptr& actor, int diff)
    {
        const ESM::RefId& script = actor.getClass().getScript(actor);
        if (!script.empty())
        {
            int profit = actor.getRefData().getLocals().getIntVar(script, "minimumprofit");
            profit += diff;
            actor.getRefData().getLocals().setVarByInt(script, "minimumprofit", profit);
        }
    }

}

namespace MWGui
{
    CompanionItemModel::CompanionItemModel(const MWWorld::Ptr& actor)
        : InventoryItemModel(actor)
    {
    }

    MWWorld::Ptr CompanionItemModel::addItem(const ItemStack& item, size_t count, bool allowAutoEquip)
    {
        if (hasProfit(mActor))
            modifyProfit(mActor, static_cast<int>(item.mBase.getClass().getValue(item.mBase) * count));

        MWWorld::Ptr added = InventoryItemModel::addItem(item, count, allowAutoEquip);
        // tes3mp addition: the companion's inventory changes for the other players too
        mwmp::LuaWorldSync::containerChanged(mActor, added, static_cast<int>(count), true);
        return added;
    }

    MWWorld::Ptr CompanionItemModel::copyItem(const ItemStack& item, size_t count, bool allowAutoEquip)
    {
        if (hasProfit(mActor))
            modifyProfit(mActor, static_cast<int>(item.mBase.getClass().getValue(item.mBase) * count));

        MWWorld::Ptr added = InventoryItemModel::copyItem(item, count, allowAutoEquip);
        mwmp::LuaWorldSync::containerChanged(mActor, added, static_cast<int>(count), true); // tes3mp addition
        return added;
    }

    void CompanionItemModel::removeItem(const ItemStack& item, size_t count)
    {
        if (hasProfit(mActor))
            modifyProfit(mActor, -static_cast<int>(item.mBase.getClass().getValue(item.mBase) * count));

        mwmp::LuaWorldSync::containerChanged(mActor, item.mBase, static_cast<int>(count), false); // tes3mp addition
        InventoryItemModel::removeItem(item, count);
    }

    bool CompanionItemModel::hasProfit(const MWWorld::Ptr& actor)
    {
        const ESM::RefId& script = actor.getClass().getScript(actor);
        if (script.empty())
            return false;
        return actor.getRefData().getLocals().hasVar(script, "minimumprofit");
    }
}
