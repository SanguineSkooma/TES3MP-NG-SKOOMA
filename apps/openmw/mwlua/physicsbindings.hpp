#ifndef MWLUA_PHYSICSBINDINGS_H
#define MWLUA_PHYSICSBINDINGS_H

#include <sol/forward.hpp>

namespace MWLua
{
    struct Context;

    sol::table initPhysicsPackage(const Context& context);
}

#endif // MWLUA_PHYSICSBINDINGS_H
