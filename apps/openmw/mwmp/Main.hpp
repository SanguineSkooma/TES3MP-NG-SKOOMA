#ifndef OPENMW_MWMP_MAIN
#define OPENMW_MWMP_MAIN

#include "../mwworld/ptr.hpp"
#include <boost/program_options.hpp>
#include <components/files/collections.hpp>
#include <components/files/configurationmanager.hpp>
#include <components/esm/refid.hpp>
#include <string_view>

namespace mwmp
{
    class GUIController;
    class CellController;
    class LocalSystem;
    class LocalPlayer;
    class Networking;

    class Main
    {
    public:
        Main();
        ~Main();

        static void optionsDesc(boost::program_options::options_description *desc);
        static void configure(const boost::program_options::variables_map &variables);
        // tes3mp-ng change (minor): TES3MP's client config is read from the engine's active config folder, so that
        // portable installs (openmw.cfg with config="?local?...") keep their own tes3mp-client.cfg
        static bool init(std::vector<std::string> &content, Files::Collections &collections,
            const Files::ConfigurationManager &cfgMgr);
        static const Files::ConfigurationManager &getConfigurationManager();
        static void postInit();
        static bool isInitialized();
        static void destroy();
        static const Main &get();
        static void frame(float dt);

        static bool isValidPacketScript(const ESM::RefId& scriptId);
        static bool isValidPacketGlobal(std::string_view globalId);

        static std::string getResDir();

        // For automated tests: completes character generation with this name and default choices
        static const std::string& getAutoLoginName();
        static const std::string& getAutoLoginPassword();

        Networking *getNetworking() const;
        LocalSystem *getLocalSystem() const;
        LocalPlayer *getLocalPlayer() const;
        GUIController *getGUIController() const;
        CellController *getCellController() const;

        void updateWorld(float dt) const;

    private:
        static std::string resourceDir;
        static std::string address;
        static std::string serverPassword;
        static std::string autoLoginName;
        static std::string autoLoginPassword;
        static const Files::ConfigurationManager *configurationManager;

        Main (const Main&);
        ///< not implemented
        Main& operator= (const Main&);
        ///< not implemented
        static Main *pMain;
        Networking *mNetworking;
        LocalSystem *mLocalSystem;
        LocalPlayer *mLocalPlayer;

        GUIController *mGUIController;
        CellController *mCellController;

        std::string server;
        unsigned short port;
    };
}

#endif //OPENMW_MWMP_MAIN
