#include "NpcMemory.hpp"

#include <charconv>
#include <map>
#include <mutex>
#include <optional>

#include <components/esm3/loadnpc.hpp>
#include <components/openmw-mp/TimedLog.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/world.hpp"
#include "../mwmechanics/npcstats.hpp"
#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/ptr.hpp"
#include "../mwworld/scene.hpp"

#include "LuaSync.hpp"
#include "PlayerList.hpp"

namespace mwmp
{
    namespace
    {
        std::map<std::string, int> sDispositions;
        bool sLoaded = false;
        bool sChanged = false;
        float sSendDelay = 0.f;
        std::mutex sReceivedMutex;
        std::optional<std::string> sReceived;

        bool applies(const MWWorld::Ptr& npc)
        {
            return LuaSync::isEnabled() && !npc.isEmpty() && npc.getClass().isNpc() && !PlayerList::isDedicatedPlayer(npc)
                && npc != MWBase::Environment::get().getWorld()->getPlayerPtr();
        }

        // The same on every client: the record, and for placed NPCs which reference of it
        std::string keyOf(const MWWorld::Ptr& npc)
        {
            std::string key = npc.getCellRef().getRefId().serializeText();
            key += '#';
            key += std::to_string(npc.getCellRef().getMpRefNumIndex());
            key += '-';
            key += std::to_string(npc.getCellRef().getMpNum());
            return key;
        }
    }

    void NpcMemory::dispositionChanged(const MWWorld::Ptr& npc)
    {
        if (!applies(npc))
            return;
        const int value = npc.getClass().getNpcStats(npc).getBaseDisposition();
        auto [it, inserted] = sDispositions.try_emplace(keyOf(npc), value);
        if (!inserted && it->second == value)
            return;
        it->second = value;
        if (!sChanged)
            sSendDelay = 2.f; // a persuasion session changes it many times
        sChanged = true;
    }

    void NpcMemory::apply(const MWWorld::Ptr& npc, MWMechanics::NpcStats& stats)
    {
        if (!sLoaded || !applies(npc))
            return;
        auto it = sDispositions.find(keyOf(npc));
        if (it != sDispositions.end())
            stats.setBaseDisposition(it->second);
    }

    void NpcMemory::receive(std::string data)
    {
        std::lock_guard lock(sReceivedMutex);
        sReceived = std::move(data);
    }

    static void load(std::string_view data)
    {
        sDispositions.clear();
        while (!data.empty())
        {
            const std::size_t end = data.find('\n');
            std::string_view line = data.substr(0, end);
            data = end == std::string_view::npos ? std::string_view() : data.substr(end + 1);
            const std::size_t tab = line.rfind('\t');
            if (tab == std::string_view::npos)
                continue;
            int value = 0;
            const std::string_view number = line.substr(tab + 1);
            if (std::from_chars(number.data(), number.data() + number.size(), value).ec == std::errc())
                sDispositions[std::string(line.substr(0, tab))] = value;
        }
        sLoaded = true;
        sChanged = false;

        // NPCs already in the scene were created before the values arrived
        for (MWWorld::CellStore* cell : MWBase::Environment::get().getWorldScene()->getActiveCells())
        {
            cell->forEachType<ESM::NPC>([](const MWWorld::Ptr& npc) {
                if (npc.getRefData().getCustomData() != nullptr)
                    NpcMemory::apply(npc, npc.getClass().getNpcStats(npc));
                return true;
            });
        }
        LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "Loaded the dispositions of %zu NPCs towards this player",
            sDispositions.size());
    }

    void NpcMemory::update(float dt)
    {
        std::optional<std::string> received;
        {
            std::lock_guard lock(sReceivedMutex);
            received.swap(sReceived);
        }
        if (received)
            load(*received);

        if (!sChanged || !sLoaded)
            return;
        sSendDelay -= dt;
        if (sSendDelay > 0.f)
            return;
        std::string data;
        for (const auto& [key, value] : sDispositions)
        {
            data += key;
            data += '\t';
            data += std::to_string(value);
            data += '\n';
        }
        sChanged = false;
        LuaSync::get().sendNpcMemory(std::move(data));
    }

    void NpcMemory::clear()
    {
        {
            std::lock_guard lock(sReceivedMutex);
            sReceived.reset();
        }
        sDispositions.clear();
        sLoaded = false;
        sChanged = false;
    }
}
