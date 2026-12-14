#ifndef MWLUA_OBJECTBINDINGS_H
#define MWLUA_OBJECTBINDINGS_H

#include <string_view>

#include <sol/forward.hpp>

namespace MWWorld
{
    class Ptr;
}

namespace MWLua
{
    struct Context;
    class LuaManager;

    // tes3mp addition: applies a change a global script on another client made to this client's player (an item
    // given or taken, a teleport), see the "MP." calls in objectbindings.cpp
    void mpApplyPlayerCall(
        LuaManager& manager, const MWWorld::Ptr& player, std::string_view function, const sol::table& args);

    void initObjectBindingsForLocalScripts(const Context& context);
    void initObjectBindingsForGlobalScripts(const Context& context);
}

#endif // MWLUA_OBJECTBINDINGS_H
