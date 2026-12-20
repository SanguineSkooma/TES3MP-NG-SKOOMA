#include <cstdlib>

#include <components/openmw-mp/Utils.hpp>
#include <components/openmw-mp/TimedLog.hpp>
#include <components/openmw-mp/Version.hpp>
#include <components/openmw-mp/IniSettings.hpp>
#include <components/misc/strings/algorithm.hpp>
#include <components/files/conversion.hpp>

#include <components/esm3/esmwriter.hpp>
#include <components/files/configurationmanager.hpp>

#include "../mwbase/environment.hpp"

#include "../mwclass/creature.hpp"
#include "../mwclass/npc.hpp"

#include "../mwdialogue/dialoguemanagerimp.hpp"

#include "../mwgui/windowmanagerimp.hpp"

#include "../mwinput/inputmanagerimp.hpp"

#include "../mwmechanics/aitravel.hpp"
#include "../mwmechanics/creaturestats.hpp"
#include "../mwmechanics/mechanicsmanagerimp.hpp"
#include "../mwmechanics/spellcasting.hpp"

#include "../mwscript/scriptmanagerimp.hpp"

#include "../mwstate/statemanagerimp.hpp"

#include "../mwworld/cellstore.hpp"
#include "../mwworld/customdata.hpp"
#include "../mwworld/inventorystore.hpp"
#include "../mwworld/manualref.hpp"
#include "../mwworld/player.hpp"
#include "../mwworld/ptr.hpp"
#include "../mwworld/worldimp.hpp"

#include "Main.hpp"
#include "LuaSync.hpp"
#include "Networking.hpp"
#include "LocalSystem.hpp"
#include "LocalPlayer.hpp"
#include "DedicatedPlayer.hpp"
#include "PlayerList.hpp"
#include "GUIController.hpp"
#include "CellController.hpp"
#include "MechanicsHelper.hpp"
#include "RecordHelper.hpp"

/*
    Start of tes3mp addition

    Include additional headers for multiplayer purposes
*/
#include "CrimeSync.hpp"
#include "LuaWorldSync.hpp"
#include "ScriptSync.hpp"
/*
    End of tes3mp addition
*/

using namespace mwmp;

Main *Main::pMain = 0;
std::string Main::address = "";
std::string Main::serverPassword = TES3MP_DEFAULT_PASSW;
std::string Main::resourceDir = "";

std::string Main::getResDir()
{
    return resourceDir;
}

std::string Main::autoLoginName;
std::string Main::autoLoginPassword;
const Files::ConfigurationManager *Main::configurationManager = nullptr;

const std::string& Main::getAutoLoginName()
{
    return autoLoginName;
}

const std::string& Main::getAutoLoginPassword()
{
    return autoLoginPassword;
}

Main::Main()
{
    LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "tes3mp started");
    mNetworking = new Networking();
    mLocalSystem = new LocalSystem();
    mLocalPlayer = new LocalPlayer();
    mGUIController = new GUIController();
    mCellController = new CellController();

    server = "mp.tes3mp.com";
    port = 25565;
}

Main::~Main()
{
    LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "tes3mp stopped");
    delete mNetworking;
    delete mLocalSystem;
    delete mLocalPlayer;
    delete mCellController;
    delete mGUIController;
    PlayerList::cleanUp();
}

void Main::optionsDesc(boost::program_options::options_description *desc)
{
    namespace bpo = boost::program_options;
    desc->add_options()
            ("connect", bpo::value<std::string>()->default_value(""),
                        "connect to server (e.g. --connect=127.0.0.1:25565)")
            ("password", bpo::value<std::string>()->default_value(TES3MP_DEFAULT_PASSW),
                        "сonnect to a secured server. (e.g. --password=AnyPassword")
            ("tes3mp-autologin", bpo::value<std::string>()->default_value(""),
                        "for automated tests: complete character generation with this name and default choices")
            ("tes3mp-autologin-password", bpo::value<std::string>()->default_value(""),
                        "for automated tests: answer the server's password prompts with this test password");
}

void Main::configure(const boost::program_options::variables_map &variables)
{
    Main::address = variables["connect"].as<std::string>();
    Main::serverPassword = variables["password"].as<std::string>();
    Main::autoLoginName = variables["tes3mp-autologin"].as<std::string>();
    Main::autoLoginPassword = variables["tes3mp-autologin-password"].as<std::string>();

    resourceDir = Files::pathToUnicodeString(variables["resources"].as<Files::MaybeQuotedPath>());
}

bool Main::init(std::vector<std::string> &content, Files::Collections &collections,
    const Files::ConfigurationManager &cfgMgr)
{
    assert(!pMain);
    pMain = new Main();
    configurationManager = &cfgMgr;

    IniSettings manager;
    manager.loadDefaultAndUser(cfgMgr, "tes3mp-client");

    int logLevel = manager.getInt("logLevel", "General");
    TimedLog::SetLevel(logLevel);
    if (address.empty())
    {
        pMain->server = manager.getString("destinationAddress", "General");
        pMain->port = (unsigned short) manager.getInt("port", "General");

        serverPassword = manager.getString("password", "General");
        if (serverPassword.empty())
            serverPassword = TES3MP_DEFAULT_PASSW;
    }
    else
    {
        size_t delimPos = address.find(':');
        pMain->server = address.substr(0, delimPos);
        pMain->port = atoi(address.substr(delimPos + 1).c_str());
    }
    get().mLocalSystem->serverPassword = serverPassword;

    pMain->mNetworking->connect(pMain->server, pMain->port, content, collections);

    return pMain->mNetworking->isConnected();
}

void Main::postInit()
{
    pMain->mGUIController->setupChat();

    const MWBase::Environment &environment = MWBase::Environment::get();
    environment.getStateManager()->newGame(true);
    MWBase::Environment::get().getMechanicsManager()->toggleAI();
    RecordHelper::createPlaceholderInteriorCell();
}

bool Main::isInitialized()
{
    return pMain != nullptr;
}

void Main::destroy()
{
    assert(pMain);

    delete pMain;
    pMain = 0;
}

void Main::frame(float dt)
{
    get().getNetworking()->update();

    PlayerList::update(dt);
    get().getCellController()->updateDedicated(dt);
    get().updateWorld(dt);

    get().getGUIController()->update(dt);

    LuaWorldSync::flush();
    CrimeSync::update(dt);
    ScriptSync::get().update(dt);
    LuaSync::get().update(dt);
}

void Main::updateWorld(float dt) const
{

    if (!mLocalPlayer->processCharGen())
        return;

    static bool init = true;
    if (init)
    {
        init = false;
        LOG_MESSAGE_SIMPLE(TimedLog::LOG_INFO, "Sending ID_PLAYER_BASEINFO to server");

        mNetworking->getPlayerPacket(ID_PLAYER_BASEINFO)->setPlayer(getLocalPlayer());
        mNetworking->getPlayerPacket(ID_LOADED)->setPlayer(getLocalPlayer());
        mNetworking->getPlayerPacket(ID_PLAYER_BASEINFO)->Send();
        mNetworking->getPlayerPacket(ID_LOADED)->Send();
        mLocalPlayer->updateStatsDynamic(true);
        get().getGUIController()->setChatVisible(true);
    }
    else
    {
        mLocalPlayer->update();
        mCellController->updateLocal(false);
    }
}

const Files::ConfigurationManager &Main::getConfigurationManager()
{
    assert(configurationManager);
    return *configurationManager;
}

const Main &Main::get()
{
    return *pMain;
}

Networking *Main::getNetworking() const
{
    return mNetworking;
}

LocalSystem *Main::getLocalSystem() const
{
    return mLocalSystem;
}

LocalPlayer *Main::getLocalPlayer() const
{
    return mLocalPlayer;
}

GUIController *Main::getGUIController() const
{
    return mGUIController;
}

CellController *Main::getCellController() const
{
    return mCellController;
}

bool Main::isValidPacketScript(const ESM::RefId& scriptId)
{
    return ScriptSync::get().isListedScript(scriptId);
}

bool Main::isValidPacketGlobal(std::string_view globalId)
{
    return ScriptSync::get().isListedGlobal(globalId);
}
