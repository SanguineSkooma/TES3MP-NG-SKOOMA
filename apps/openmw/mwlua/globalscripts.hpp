#ifndef MWLUA_GLOBALSCRIPTS_H
#define MWLUA_GLOBALSCRIPTS_H

#include <components/lua/luastate.hpp>
#include <components/lua/scriptscontainer.hpp>

#include "object.hpp"

namespace MWLua
{

    class GlobalScripts : public LuaUtil::ScriptsContainer
    {
    public:
        GlobalScripts(LuaUtil::LuaState* lua)
            : LuaUtil::ScriptsContainer(lua, "Global")
        {
            registerEngineHandlers({
                &mObjectActiveHandlers,
                &mActorActiveHandlers,
                &mItemActiveHandlers,
                &mNewGameHandlers,
                &mPlayerAddedHandlers,
                &mOnActivateHandlers,
                &mOnUseItemHandlers,
                &mOnNewExteriorHandlers,
                &mOnDroppedHandlers, // tes3mp addition
                &mOnPlacedHandlers, // tes3mp addition
            });
        }

        void newGameStarted() { callEngineHandlers(mNewGameHandlers); }
        // tes3mp addition: onNewGame for the scripts `deliver` accepts (by script id)
        template <typename Pred>
        void mpNewGameStarted(const Pred& deliver)
        {
            callEngineHandlersIf(mNewGameHandlers, deliver);
        }
        void objectActive(const GObject& obj) { callEngineHandlers(mObjectActiveHandlers, obj); }
        // tes3mp addition: the same events for the scripts `deliver` accepts (by script id)
        template <typename Pred>
        void mpObjectActive(const GObject& obj, bool isActor, bool isItem, const Pred& deliver)
        {
            callEngineHandlersIf(mObjectActiveHandlers, deliver, obj);
            if (isActor)
                callEngineHandlersIf(mActorActiveHandlers, deliver, obj);
            if (isItem)
                callEngineHandlersIf(mItemActiveHandlers, deliver, obj);
        }
        void actorActive(const GObject& obj) { callEngineHandlers(mActorActiveHandlers, obj); }
        void itemActive(const GObject& obj) { callEngineHandlers(mItemActiveHandlers, obj); }
        void playerAdded(const GObject& obj) { callEngineHandlers(mPlayerAddedHandlers, obj); }
        void onActivate(const GObject& obj, const GObject& actor)
        {
            callEngineHandlers(mOnActivateHandlers, obj, actor);
        }
        void onUseItem(const GObject& obj, const GObject& actor, bool force)
        {
            callEngineHandlers(mOnUseItemHandlers, obj, actor, force);
        }
        void onNewExterior(const GCell& cell) { callEngineHandlers(mOnNewExteriorHandlers, cell); }
        // tes3mp addition
        void onDropped(const GObject& obj, const GObject& actor) { callEngineHandlers(mOnDroppedHandlers, obj, actor); }
        void onPlaced(const GObject& obj, const GObject& actor) { callEngineHandlers(mOnPlacedHandlers, obj, actor); }

    private:
        EngineHandlerList mObjectActiveHandlers{ "onObjectActive" };
        EngineHandlerList mOnDroppedHandlers{ "onDropped" }; // tes3mp addition
        EngineHandlerList mOnPlacedHandlers{ "onPlaced" }; // tes3mp addition
        EngineHandlerList mActorActiveHandlers{ "onActorActive" };
        EngineHandlerList mItemActiveHandlers{ "onItemActive" };
        EngineHandlerList mNewGameHandlers{ "onNewGame" };
        EngineHandlerList mPlayerAddedHandlers{ "onPlayerAdded" };
        EngineHandlerList mOnActivateHandlers{ "onActivate" };
        EngineHandlerList mOnUseItemHandlers{ "_onUseItem" };
        EngineHandlerList mOnNewExteriorHandlers{ "onNewExterior" };
    };

}

#endif // MWLUA_GLOBALSCRIPTS_H
