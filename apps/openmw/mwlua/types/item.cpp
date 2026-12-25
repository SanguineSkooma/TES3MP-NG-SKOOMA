#include <sol/sol.hpp>

#include "../../mwmechanics/spellutil.hpp"
#include "../../mwworld/class.hpp"

#include "../itemdata.hpp"

#include "types.hpp"

#include "../../mwmp/LuaWorldSync.hpp" // tes3mp addition

namespace MWLua
{
    void addItemBindings(sol::table item, const Context& context)
    {
        // Deprecated. Moved to itemData; should be removed later
        item["getEnchantmentCharge"] = [](const Object& object) -> sol::optional<float> {
            float charge = object.ptr().getCellRef().getEnchantmentCharge();
            if (charge == -1)
                return sol::nullopt;
            else
                return charge;
        };
        item["setEnchantmentCharge"] = [](const GObject& object, sol::optional<float> charge) {
            // tes3mp addition: shared like itemData(item).enchantmentCharge
            const mwmp::LuaWorldSync::ItemData before = mwmp::LuaWorldSync::captureItemData(object.ptr());
            object.ptr().getCellRef().setEnchantmentCharge(charge.value_or(-1));
            mwmp::LuaWorldSync::post(
                [object, before] { mwmp::LuaWorldSync::itemDataChanged(object.ptr(), before); });
        };
        item["isRestocking"]
            = [](const Object& object) -> bool { return object.ptr().getCellRef().getCount(false) < 0; };

        item["isCarriable"] = [](const Object& object) -> bool { return object.ptr().getClass().isItem(object.ptr()); };

        addItemDataBindings(item, context);
        item["levelledItems"] = addLevelledItemBindings(context);
    }
}
