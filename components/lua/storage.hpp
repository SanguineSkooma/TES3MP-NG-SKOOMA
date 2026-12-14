#ifndef COMPONENTS_LUA_STORAGE_H
#define COMPONENTS_LUA_STORAGE_H

#include <map>
#include <sol/sol.hpp>
#include <stdexcept>
#include <tuple> // tes3mp addition
#include <vector> // tes3mp addition

#include "asyncpackage.hpp"
#include "serialization.hpp"

namespace LuaUtil
{
    class LuaView;

    class LuaStorage
    {
    public:
        static void initLuaBindings(LuaUtil::LuaView& view);
        static sol::table initGlobalPackage(LuaUtil::LuaView& view, LuaStorage* globalStorage);
        static sol::table initLocalPackage(LuaUtil::LuaView& view, LuaStorage* globalStorage);
        static sol::table initPlayerPackage(
            LuaUtil::LuaView& view, LuaStorage* globalStorage, LuaStorage* playerStorage);
        static sol::table initMenuPackage(LuaUtil::LuaView& view, LuaStorage* globalStorage, LuaStorage* playerStorage);
        static sol::table initLoadPackage(LuaUtil::LuaView& view, LuaStorage* playerStorage);

        explicit LuaStorage() {}

        void clearTemporaryAndRemoveCallbacks();
        void load(lua_State* state, const std::filesystem::path& path);
        void save(lua_State* state, const std::filesystem::path& path) const;

        sol::object getSection(
            lua_State* state, std::string_view sectionName, bool readOnly, bool forMenuScripts = false);
        sol::object getMutableSection(lua_State* state, std::string_view sectionName, bool forMenuScripts = false)
        {
            return getSection(state, sectionName, false, forMenuScripts);
        }
        sol::object getReadOnlySection(lua_State* state, std::string_view sectionName)
        {
            return getSection(state, sectionName, true);
        }
        sol::table getAllSections(lua_State* state, bool readOnly = false);

        void setSingleValue(std::string_view section, std::string_view key, const sol::object& value)
        {
            getSection(section)->set(key, value);
        }

        void setSectionValues(std::string_view section, const sol::optional<sol::table>& values)
        {
            getSection(section)->setAll(values);
        }

        class Listener
        {
        public:
            virtual ~Listener() = default;
            virtual void valueChanged(
                std::string_view section, std::string_view key, const sol::object& value) const = 0;
            virtual void sectionReplaced(std::string_view section, const sol::optional<sol::table>& values) const = 0;
        };
        void setListener(const Listener* listener) { mListener = listener; }
        // tes3mp additions
        // Empties every section, keeping the section objects that scripts already hold
        void clearAllValues()
        {
            for (auto& [name, section] : mData)
                section->mValues.clear();
        }
        bool isTemporarySection(std::string_view sectionName) const
        {
            auto it = mData.find(sectionName);
            return it != mData.end() && it->second->mLifeTime == Section::Temporary;
        }
        // Empties temporary sections (such as registered settings groups) before scripts are restarted, keeping
        // the callbacks of scripts that keep running
        void clearTemporaryValues()
        {
            for (auto& [name, section] : mData)
                if (section->mLifeTime == Section::Temporary)
                    section->mValues.clear();
        }
        bool isPersistentSection(std::string_view sectionName) const
        {
            auto it = mData.find(sectionName);
            return it != mData.end() && it->second->mLifeTime == Section::Persistent;
        }
        void setActive(bool active) { mActive = active; }
        // Serialized values of persistent sections whose names start with `prefix`: section, key, value
        std::vector<std::tuple<std::string, std::string, std::string>> getSerializedValues(
            std::string_view prefix) const
        {
            std::vector<std::tuple<std::string, std::string, std::string>> result;
            for (const auto& [name, section] : mData)
            {
                if (section->mLifeTime != Section::Persistent || !name.starts_with(prefix))
                    continue;
                for (const auto& [key, value] : section->mValues)
                    result.emplace_back(std::string(name), key, value.mSerializedValue);
            }
            return result;
        }
        bool hasValue(std::string_view sectionName, std::string_view key) const
        {
            auto it = mData.find(sectionName);
            return it != mData.end() && it->second->mValues.contains(key);
        }

    private:
        class Value
        {
        public:
            Value() {}
            Value(const sol::object& value)
                : mSerializedValue(serialize(value))
            {
            }
            sol::object getCopy(lua_State* state) const;
            sol::object getReadOnly(lua_State* state) const;

        private:
            friend class LuaStorage; // tes3mp addition, getSerializedValues
            std::string mSerializedValue;
            mutable sol::main_object mReadOnlyValue = sol::nil;
        };

        struct Section
        {
            enum LifeTime
            {
                Persistent,
                GameSession,
                Temporary
            };

            explicit Section(LuaStorage* storage, std::string name)
                : mStorage(storage)
                , mSectionName(std::move(name))
            {
            }
            const Value& get(std::string_view key) const;
            void set(std::string_view key, const sol::object& value);
            void setAll(const sol::optional<sol::table>& values);
            sol::table asTable(lua_State* state);
            void runCallbacks(sol::optional<std::string_view> changedKey);
            void throwIfCallbackRecursionIsTooDeep();

            LuaStorage* mStorage;
            std::string mSectionName;
            std::map<std::string, Value, std::less<>> mValues;
            std::vector<Callback> mCallbacks;
            std::vector<Callback> mMenuScriptsCallbacks; // menu callbacks are in a separate vector because we don't
                                                         // remove them in clear()
            LifeTime mLifeTime = Persistent;
            static Value sEmpty;

            void checkIfActive() const { mStorage->checkIfActive(); }
        };
        struct SectionView
        {
            std::shared_ptr<Section> mSection;
            bool mReadOnly;
            bool mForMenuScripts = false;
        };

        const std::shared_ptr<Section>& getSection(std::string_view sectionName);

        std::map<std::string_view, std::shared_ptr<Section>> mData;
        const Listener* mListener = nullptr;
        std::set<const Section*> mRunningCallbacks;
        bool mActive = false;
        void checkIfActive() const
        {
            if (!mActive)
                throw std::logic_error("Trying to access inactive storage");
        }
        static void registerLifeTime(LuaUtil::LuaView& view, sol::table& res);
    };

}

#endif // COMPONENTS_LUA_STORAGE_H
