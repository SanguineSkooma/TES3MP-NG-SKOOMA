#include "ScriptAnalysis.hpp"

#include <algorithm>
#include <map>
#include <unordered_set>

namespace mwmp::ScriptAnalysis
{
    namespace
    {
        using Names = std::unordered_set<std::string_view>;

        struct Token
        {
            enum Type : std::uint8_t
            {
                Word,
                Quoted,
                Number,
                Operator
            };
            Type mType;
            std::string mText; // in lower case
        };

        char lower(char c)
        {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        }

        bool isWordCharacter(char c)
        {
            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '`' || c == '\''
                || static_cast<unsigned char>(c) >= 0x80;
        }

        bool isDigit(char c)
        {
            return c >= '0' && c <= '9';
        }

        std::vector<Token> tokenize(std::string_view line)
        {
            std::vector<Token> tokens;
            for (std::size_t i = 0; i < line.size();)
            {
                const char c = lower(line[i]);
                if (c == ';')
                    break;
                if (c == ' ' || c == '\t' || c == ',' || c == '\r')
                {
                    ++i;
                    continue;
                }
                std::string text;
                if (c == '"')
                {
                    ++i;
                    while (i < line.size() && line[i] != '"')
                        text += lower(line[i++]);
                    ++i;
                    tokens.push_back({ Token::Quoted, std::move(text) });
                }
                else if (isWordCharacter(c) || (c == '.' && i + 1 < line.size() && isDigit(line[i + 1])))
                {
                    bool number = true;
                    while (i < line.size())
                    {
                        const char next = lower(line[i]);
                        if (!isWordCharacter(next) && !(next == '.' && number))
                            break;
                        number = number && (isDigit(next) || next == '.');
                        text += next;
                        ++i;
                    }
                    tokens.push_back({ number ? Token::Number : Token::Word, std::move(text) });
                }
                else if (c == '-' && i + 1 < line.size() && line[i + 1] == '>')
                {
                    i += 2;
                    tokens.push_back({ Token::Operator, "->" });
                }
                else
                {
                    ++i;
                    tokens.push_back({ Token::Operator, std::string(1, c) });
                }
            }
            return tokens;
        }

        // What an expression or a condition depends on
        enum Fact : unsigned
        {
            PerPlayer = 1, // differs between players
            Proximity = 2, // how far the player is from something
            Volatile = 4, // changes by itself all the time
            Event = 8, // only true on the client where something happened, at that moment
            PlayerItself = 16 // a property of the player, such as a statistic or the inventory
        };

        const Names sEvents{ "onactivate", "ondeath", "onknockout", "onmurder", "onpchitme", "getbuttonpressed",
            "hitonme", "hitattemptonme" };
        const Names sPlayerEvents{ "onpcadd", "onpcdrop", "onpcequip", "onpcrepair", "onpcsoulgemuse" };
        const Names sPerPlayer{ "getpccell", "getpcrank", "pcexpelled", "getpcfacrep", "getpcsneaking", "getpcrunning",
            "getpcsleep", "getpctraveling", "getpcjumping", "getpcinjail", "getpccrimelevel", "cellchanged",
            "getstandingpc", "getcollidingpc", "getplayercontrolsdisabled", "getplayerjumpingdisabled",
            "getplayerlookingdisabled", "getplayermagicdisabled", "getplayerviewswitchdisabled",
            "getplayerfightingdisabled", "getinterior", "pcrace", "pcvampire", "pcwerewolf", "pcgold", "chargenstate",
            "crimegolddiscount", "crimegoldturnin", "pchascrimegold", "pchasgolddiscount", "pchasturnin",
            "pcget3rdperson" };
        const Names sVolatile{ "getsecondspassed", "getpos", "getangle", "getdistance", "random", "getcurrenttime",
            "getwindspeed", "gamehour", "random100", "menumode", "getcurrentweather", "getcurrentaipackage",
            "gethealth", "getmagicka", "getfatigue", "gethealthgetratio", "getlos", "getlineofsight", "getdetected",
            "getmasserphase", "getsecundaphase", "getforcesneak", "getweapondrawn", "getspellreadied" };
        // These change the player or what the player sees, without naming the player
        const Names sPlayerCommands{ "placeatpc", "enableplayercontrols", "disableplayercontrols",
            "enableplayerfighting", "disableplayerfighting", "enableplayerjumping", "disableplayerjumping",
            "enableplayerlooking", "disableplayerlooking", "enableplayermagic", "disableplayermagic",
            "enableplayerviewswitch", "disableplayerviewswitch", "enablevanitymode", "disablevanitymode",
            "enableteleporting", "disableteleporting", "enablelevitation", "disablelevitation", "enablerest", "fadein",
            "fadeout", "fadeto", "pcjoinfaction", "pcraiserank", "pclowerrank", "pcclearexpelled", "pcexpell",
            "setpcfacrep", "modpcfacrep", "setpccrimelevel", "modpccrimelevel", "payfine", "payfinethief", "gotojail",
            "wakeuppc", "showrestmenu", "pcforce1stperson", "pcforce3rdperson", "enablestatsmenu",
            "enableinventorymenu", "enablemagicmenu", "enablemapmenu", "enablestatreviewmenu", "becomewerewolf",
            "undowerewolf", "setwerewolfacrobatics", "turnmoonred", "turnmoonwhite" };
        const Names sMoveCommands{ "move", "moveworld", "rotate", "rotateworld", "setpos", "setangle", "setatstart" };
        // The engine sets or reads these itself
        const Names sEngineLocals{ "onpcadd", "onpcdrop", "onpcequip", "onpchitme", "onpcrepair", "onpcsoulgemuse",
            "pcskipequip", "companion", "minimumprofit", "stayoutside" };

        const Names sDates{ "day", "month", "year", "dayspassed" };
        const Names sPersonalNames{ "_rent", "_bet", "wager", "loan", "bank", "contract", "merc_", "hired", "follow",
            "compan" };

        struct Expression
        {
            unsigned mFacts = 0;
            std::vector<std::string> mVariables; // local or global variables by name
            std::string mText; // to compare values
        };

        struct Assignment
        {
            Expression mValue;
            unsigned mGuardFacts = 0;
            std::vector<std::string> mGuardVariables;
            bool mIsDialogue = false;
        };

        struct Variable
        {
            std::vector<Assignment> mAssignments;
            unsigned mTaint = 0; // facts of the values it's given
            bool mGuardsPlayerCommand = false;
            bool mGuardsButton = false;
            bool mIsFloat = false;
        };

        // The local variables a branch asks about and the ones it sets
        struct Branch
        {
            std::vector<std::string> mAsked;
            std::vector<std::pair<std::string, std::size_t>> mSet; // name and index of the assignment
        };

        struct Command
        {
            std::string mName;
            std::string mObject; // of object->command, in lower case, or empty
            std::string mArgument;
            unsigned mGuardFacts = 0;
            std::vector<std::string> mGuardVariables;
        };

        struct Script
        {
            bool mIsDialogue = false;
            std::string mId;
            std::map<std::string, Variable, std::less<>> mLocals;
            std::vector<Command> mCommands;
            std::vector<Branch> mBranches;
            std::vector<std::string> mMemberWrites; // variables of other scripts or objects
            std::set<std::string> mGlobalsRead;
            unsigned mFacts = 0; // of everything it reads
            bool mNamesPlayer = false;
            bool mReadsPlayerState = false; // something about the player other than the cell
            bool mAsksPlayer = false; // a message box with buttons
        };

        struct Block
        {
            Expression mGuard; // every condition that decides whether this branch runs
            Expression mBranches; // the conditions of this if and its elseifs so far
            bool mEndsWithReturn = false;
            bool mHadReturn = false; // at the end of an earlier branch
            bool mIsWhile = false;
            std::size_t mBranch = 0; // index in Script::mBranches
        };

        void merge(Expression& into, const Expression& from)
        {
            into.mFacts |= from.mFacts;
            for (const std::string& name : from.mVariables)
            {
                if (std::find(into.mVariables.begin(), into.mVariables.end(), name) == into.mVariables.end())
                    into.mVariables.push_back(name);
            }
        }

        class Analyser
        {
        public:
            explicit Analyser(const std::function<bool(const std::string&)>& isGlobal)
                : mIsGlobal(isGlobal)
            {
            }

            void parse(const Source& source)
            {
                Script& script = mScripts.emplace_back();
                script.mIsDialogue = source.mIsDialogue;
                for (char c : source.mId)
                    script.mId += lower(c);

                std::vector<Block> blocks(1);
                std::string_view text = source.mText;
                while (!text.empty())
                {
                    const std::size_t end = text.find('\n');
                    parseLine(script, blocks, tokenize(text.substr(0, end)));
                    text = end == std::string_view::npos ? std::string_view() : text.substr(end + 1);
                }
            }

            Result evaluate(const std::vector<std::string>& startupScripts)
            {
                // Changes to an object's variables by other scripts and by dialogue are known by the variable's name
                // only: which script the object has isn't known here
                for (const Script& script : mScripts)
                    mMemberWrites.insert(script.mMemberWrites.begin(), script.mMemberWrites.end());

                spreadFacts();

                Result result;
                result.mStartupScripts = findStartupScripts(startupScripts);
                for (const auto& [name, variable] : mGlobals)
                    result.mGlobals.emplace(name, classifyGlobal(name, variable));

                const std::unordered_set<std::string> started = findStartedScripts();

                for (const Script& script : mScripts)
                {
                    if (script.mIsDialogue)
                        continue;
                    ScriptInfo info;
                    info.mSharedLocals = findSharedLocals(script);
                    bool sharesAll = true;
                    for (const auto& [name, variable] : script.mLocals)
                    {
                        if (info.mSharedLocals.contains(name))
                        {
                            if (isSettled(variable))
                                info.mSettledLocals.insert(name);
                        }
                        else if (!variable.mIsFloat && !variable.mAssignments.empty())
                            sharesAll = false;
                    }
                    const bool moves = std::any_of(
                        script.mCommands.begin(), script.mCommands.end(), [](const Command& command) {
                            return sMoveCommands.contains(command.mName) && command.mObject != "player";
                        });
                    info.mMovesWithSharedState = moves && sharesAll && !info.mSharedLocals.empty();
                    info.mSwitchesByProximity = switchesByProximity(script);
                    for (const Command& command : script.mCommands)
                    {
                        if ((command.mName != "additem" && command.mName != "removeitem")
                            || command.mObject == "player")
                            continue;
                        info.mSharesItems = sharesAll && !info.mSharedLocals.empty();
                        if (command.mGuardFacts & (Event | PerPlayer))
                            info.mSettledItems = false;
                    }
                    info.mIsSharedGlobalScript = started.contains(script.mId) && !result.mStartupScripts.contains(script.mId)
                        && isAboutWorld(script, result);
                    result.mScripts.insert_or_assign(script.mId, std::move(info));
                }
                return result;
            }

        private:
            bool isVariable(const Script& script, const std::string& name) const
            {
                return script.mLocals.contains(name) || mIsGlobal(name);
            }

            Expression readExpression(Script& script, const std::vector<Token>& tokens, std::size_t begin)
            {
                Expression expression;
                for (std::size_t i = begin; i < tokens.size(); ++i)
                {
                    const Token& token = tokens[i];
                    expression.mText += token.mText;
                    if (token.mType == Token::Number || token.mType == Token::Operator)
                        continue;

                    const std::string& name = token.mText;
                    if (name == "player")
                    {
                        script.mNamesPlayer = true;
                        expression.mFacts |= PerPlayer;
                        if (i + 1 < tokens.size() && tokens[i + 1].mText == "->")
                            expression.mFacts |= PlayerItself;
                        else if (i > begin && tokens[i - 1].mText == "getdistance")
                            expression.mFacts |= Proximity;
                        continue;
                    }
                    if (token.mType == Token::Quoted)
                        continue;
                    if (sEvents.contains(name))
                        expression.mFacts |= Event;
                    if (sPlayerEvents.contains(name))
                        expression.mFacts |= Event | PerPlayer | PlayerItself;
                    if (sPerPlayer.contains(name))
                    {
                        expression.mFacts |= PerPlayer;
                        script.mReadsPlayerState = script.mReadsPlayerState || name != "getpccell";
                    }
                    if (sVolatile.contains(name))
                        expression.mFacts |= Volatile;
                    if (isVariable(script, name))
                    {
                        expression.mVariables.push_back(name);
                        if (!script.mLocals.contains(name))
                            script.mGlobalsRead.insert(name);
                    }
                }
                script.mFacts |= expression.mFacts;
                return expression;
            }

            Variable* findVariable(Script& script, const std::string& name)
            {
                if (auto found = script.mLocals.find(name); found != script.mLocals.end())
                    return &found->second;
                if (mIsGlobal(name))
                    return &mGlobals[name];
                return nullptr;
            }

            void parseLine(Script& script, std::vector<Block>& blocks, std::vector<Token> tokens)
            {
                // Some scripts have stray operators in front
                while (!tokens.empty() && tokens.front().mType == Token::Operator)
                    tokens.erase(tokens.begin());
                if (tokens.empty())
                    return;

                const std::string first = tokens[0].mType == Token::Word ? tokens[0].mText : std::string();

                if (first == "begin" || first == "end")
                    return;
                if (first == "short" || first == "long" || first == "float")
                {
                    if (tokens.size() > 1)
                        script.mLocals[tokens[1].mText].mIsFloat = first == "float";
                    return;
                }
                if (first == "if" || first == "while")
                {
                    Block block;
                    block.mBranches = readExpression(script, tokens, 1);
                    block.mGuard = blocks.back().mGuard;
                    block.mIsWhile = first == "while";
                    merge(block.mGuard, block.mBranches);
                    noteButton(script, tokens, block.mGuard);
                    block.mBranch = addBranch(script, block.mBranches);
                    blocks.push_back(std::move(block));
                    return;
                }
                if (first == "elseif" || first == "else")
                {
                    if (blocks.size() < 2)
                        return;
                    Block& block = blocks.back();
                    merge(block.mBranches, readExpression(script, tokens, 1));
                    block.mGuard = blocks[blocks.size() - 2].mGuard;
                    merge(block.mGuard, block.mBranches);
                    noteButton(script, tokens, block.mGuard);
                    block.mHadReturn = block.mHadReturn || block.mEndsWithReturn;
                    block.mEndsWithReturn = false;
                    block.mBranch = addBranch(script, block.mBranches);
                    return;
                }
                if (first == "endif" || first == "endwhile")
                {
                    if (blocks.size() < 2)
                        return;
                    const Block block = std::move(blocks.back());
                    blocks.pop_back();
                    blocks.back().mEndsWithReturn = false;
                    // What follows "if ... return endif" only runs when that condition is false
                    if (!block.mIsWhile && (block.mEndsWithReturn || block.mHadReturn))
                        merge(blocks.back().mGuard, block.mBranches);
                    return;
                }

                blocks.back().mEndsWithReturn = first == "return";
                if (first == "return")
                    return;
                if (first == "set")
                    parseSet(script, blocks, tokens);
                else
                    parseCommand(script, blocks.back().mGuard, tokens);
            }

            static std::size_t addBranch(Script& script, const Expression& condition)
            {
                Branch& branch = script.mBranches.emplace_back();
                for (const std::string& name : condition.mVariables)
                {
                    if (script.mLocals.contains(name))
                        branch.mAsked.push_back(name);
                }
                return script.mBranches.size() - 1;
            }

            void parseSet(Script& script, const std::vector<Block>& blocks, const std::vector<Token>& tokens)
            {
                const Expression& guard = blocks.back().mGuard;
                std::size_t to = 1;
                while (to < tokens.size() && !(tokens[to].mType == Token::Word && tokens[to].mText == "to"))
                    ++to;
                if (to < 2)
                    return;
                Assignment assignment;
                if (to < tokens.size())
                    assignment.mValue = readExpression(script, tokens, to + 1);
                assignment.mGuardFacts = guard.mFacts;
                assignment.mGuardVariables = guard.mVariables;
                assignment.mIsDialogue = script.mIsDialogue;
                noteButton(script, tokens, guard);

                // object.variable or script.variable
                if (to >= 4 && tokens[to - 2].mText == ".")
                {
                    script.mMemberWrites.push_back(tokens[to - 1].mText);
                    return;
                }
                if (Variable* variable = findVariable(script, tokens[1].mText))
                {
                    if (script.mLocals.contains(tokens[1].mText))
                    {
                        for (std::size_t i = 1; i < blocks.size(); ++i)
                            script.mBranches[blocks[i].mBranch].mSet.emplace_back(
                                tokens[1].mText, variable->mAssignments.size());
                    }
                    variable->mAssignments.push_back(std::move(assignment));
                }
                // Dialogue can set the variables of the speaker's script
                else if (script.mIsDialogue)
                    script.mMemberWrites.push_back(tokens[1].mText);
            }

            void parseCommand(Script& script, const Expression& guard, const std::vector<Token>& tokens)
            {
                Command command;
                std::size_t name = 0;
                if (tokens.size() > 2 && tokens[1].mText == "->")
                {
                    command.mObject = tokens[0].mText;
                    name = 2;
                }
                command.mName = tokens[name].mText;
                if (name + 1 < tokens.size())
                    command.mArgument = tokens[name + 1].mText;
                command.mGuardFacts = guard.mFacts;
                command.mGuardVariables = guard.mVariables;
                readExpression(script, tokens, 0);
                noteButton(script, tokens, guard);

                if (command.mName == "messagebox")
                {
                    const auto texts = std::count_if(tokens.begin(), tokens.end(),
                        [](const Token& token) { return token.mType == Token::Quoted; });
                    script.mAsksPlayer = script.mAsksPlayer || texts > 1;
                }
                script.mCommands.push_back(std::move(command));
            }

            // Variables that decide whether a script looks for the answer to its message box belong to the player who
            // was asked
            void noteButton(Script& script, const std::vector<Token>& tokens, const Expression& guard)
            {
                const bool readsButton = std::any_of(
                    tokens.begin(), tokens.end(), [](const Token& token) { return token.mText == "getbuttonpressed"; });
                if (!readsButton)
                    return;
                for (const std::string& name : guard.mVariables)
                {
                    if (Variable* variable = findVariable(script, name))
                        variable->mGuardsButton = true;
                }
            }

            static bool changesPlayer(const Command& command)
            {
                if (sPlayerCommands.contains(command.mName))
                    return true;
                return command.mObject == "player" && !command.mName.starts_with("get")
                    && command.mName != "startscript" && command.mName != "stopscript";
            }

            unsigned factsOf(const Script& script, const std::vector<std::string>& variables) const
            {
                unsigned facts = 0;
                for (const std::string& name : variables)
                {
                    if (auto local = script.mLocals.find(name); local != script.mLocals.end())
                        facts |= local->second.mTaint;
                    else if (auto global = mGlobals.find(name); global != mGlobals.end())
                        facts |= global->second.mTaint;
                }
                return facts;
            }

            // A variable given the value of a function is as good as that function in a condition
            void spreadFacts()
            {
                const Script none;
                // Variables can be given the values of other variables, so repeat a few times
                for (int round = 0; round < 3; ++round)
                {
                    for (Script& script : mScripts)
                    {
                        for (auto& [name, variable] : script.mLocals)
                        {
                            for (const Assignment& assignment : variable.mAssignments)
                                variable.mTaint
                                    |= assignment.mValue.mFacts | factsOf(script, assignment.mValue.mVariables);
                        }
                    }
                    for (auto& [name, variable] : mGlobals)
                    {
                        for (const Assignment& assignment : variable.mAssignments)
                        {
                            // What dialogue sets keeps its value afterwards
                            if (!assignment.mIsDialogue)
                                variable.mTaint
                                    |= assignment.mValue.mFacts | factsOf(none, assignment.mValue.mVariables);
                        }
                    }
                }

                for (Script& script : mScripts)
                {
                    for (auto& [name, variable] : script.mLocals)
                    {
                        for (Assignment& assignment : variable.mAssignments)
                        {
                            assignment.mGuardFacts |= factsOf(script, assignment.mGuardVariables);
                            assignment.mValue.mFacts |= factsOf(script, assignment.mValue.mVariables);
                        }
                    }
                    for (Command& command : script.mCommands)
                    {
                        command.mGuardFacts |= factsOf(script, command.mGuardVariables);
                        if (script.mIsDialogue || (command.mGuardFacts & Event) || !changesPlayer(command))
                            continue;
                        for (const std::string& name : command.mGuardVariables)
                        {
                            if (Variable* variable = findVariable(script, name))
                                variable->mGuardsPlayerCommand = true;
                        }
                    }
                }
                for (auto& [name, variable] : mGlobals)
                {
                    for (Assignment& assignment : variable.mAssignments)
                    {
                        assignment.mGuardFacts |= factsOf(none, assignment.mGuardVariables);
                        assignment.mValue.mFacts |= factsOf(none, assignment.mValue.mVariables);
                    }
                }
            }

            static bool isOnEvent(const Assignment& assignment)
            {
                return assignment.mIsDialogue || (assignment.mGuardFacts & Event) != 0;
            }

            static bool countsItself(const std::string& name, const Assignment& assignment)
            {
                const auto& variables = assignment.mValue.mVariables;
                return std::find(variables.begin(), variables.end(), name) != variables.end();
            }

            // Given different values over and over, depending on which player's client runs the script
            static bool differsBetweenPlayers(const Variable& variable)
            {
                const std::string* previous = nullptr;
                for (const Assignment& assignment : variable.mAssignments)
                {
                    if (isOnEvent(assignment) || !(assignment.mGuardFacts & PerPlayer))
                        continue;
                    if (previous != nullptr && *previous != assignment.mValue.mText)
                        return true;
                    previous = &assignment.mValue.mText;
                }
                return false;
            }

            // Rooms, money and companions that belong to one player can't be told from quest variables by what scripts
            // do with them
            static bool hasPersonalName(const std::string& name)
            {
                if (name.starts_with("rent"))
                    return true;
                return std::any_of(sPersonalNames.begin(), sPersonalNames.end(),
                    [&](std::string_view part) { return name.find(part) != std::string::npos; });
            }

            static GlobalScope classifyGlobal(const std::string& name, const Variable& variable)
            {
                if (variable.mAssignments.empty())
                    return GlobalScope::None;

                bool onlyTemporary = true;
                bool isPersonal
                    = variable.mGuardsPlayerCommand || variable.mGuardsButton || differsBetweenPlayers(variable);
                for (const Assignment& assignment : variable.mAssignments)
                {
                    const unsigned facts = assignment.mValue.mFacts;
                    if (!isOnEvent(assignment) && (facts & Volatile))
                        return GlobalScope::None;
                    if (!(facts & (Volatile | PlayerItself)))
                        onlyTemporary = false;
                    if (facts & (PerPlayer | PlayerItself))
                        isPersonal = true;
                    if (!isOnEvent(assignment) && countsItself(name, assignment))
                        isPersonal = true;
                    // The date something started for a player: a contract, a loan, a bet, a service
                    for (const std::string& other : assignment.mValue.mVariables)
                        isPersonal = isPersonal || sDates.contains(other);
                }
                if (onlyTemporary)
                    return GlobalScope::None;
                return isPersonal || hasPersonalName(name) ? GlobalScope::Personal : GlobalScope::Shared;
            }

            // A branch that changes the variable it asks about runs once, such as one that sets up the script
            static bool runsOnce(const Branch& branch)
            {
                return std::any_of(branch.mSet.begin(), branch.mSet.end(), [&](const auto& set) {
                    return std::find(branch.mAsked.begin(), branch.mAsked.end(), set.first) != branch.mAsked.end();
                });
            }

            std::set<std::string, std::less<>> findSharedLocals(const Script& script) const
            {
                // Assignments that run once, so their value stays even if it comes from something that changes
                std::set<std::pair<std::string_view, std::size_t>> once;
                for (const Branch& branch : script.mBranches)
                {
                    if (runsOnce(branch))
                        once.insert(branch.mSet.begin(), branch.mSet.end());
                }

                std::set<std::string, std::less<>> shared;
                for (const auto& [name, variable] : script.mLocals)
                {
                    const bool isShared = isSharedLocal(
                        name, variable, [&](std::size_t index) { return once.contains({ name, index }); });
                    if (isShared)
                        shared.insert(name);
                }

                // A script that remembers something when it's set up, such as where a door was, needs both what it
                // remembers and the variable that says it's set up, or neither
                for (bool changed = true; changed;)
                {
                    changed = false;
                    for (const Branch& branch : script.mBranches)
                    {
                        const bool losesValue = std::any_of(branch.mSet.begin(), branch.mSet.end(), [&](const auto& set) {
                            if (shared.contains(set.first))
                                return false;
                            const Variable& variable = script.mLocals.find(set.first)->second;
                            const Assignment& assignment = variable.mAssignments[set.second];
                            // What differs between players, such as the distance, is only used on the spot
                            return !countsItself(set.first, assignment)
                                && !(assignment.mValue.mFacts & PerPlayer) && (assignment.mValue.mFacts != 0 || !assignment.mValue.mVariables.empty());
                        });
                        if (!losesValue)
                            continue;
                        for (const auto& [name, index] : branch.mSet)
                        {
                            if (std::find(branch.mAsked.begin(), branch.mAsked.end(), name) != branch.mAsked.end())
                                changed = shared.erase(name) != 0 || changed;
                        }
                    }
                }
                return shared;
            }

            bool isSharedLocal(const std::string& name, const Variable& variable,
                const std::function<bool(std::size_t)>& runsOnlyOnce) const
            {
                if (sEngineLocals.contains(name) || variable.mGuardsButton || variable.mGuardsPlayerCommand
                    || differsBetweenPlayers(variable))
                    return false;
                if (variable.mAssignments.empty())
                    return !variable.mIsFloat && mMemberWrites.contains(name);
                bool remembers = false;
                for (std::size_t i = 0; i < variable.mAssignments.size(); ++i)
                {
                    const Assignment& assignment = variable.mAssignments[i];
                    const unsigned facts = assignment.mValue.mFacts;
                    if (facts & (Event | PerPlayer | PlayerItself))
                        return false;
                    if (isOnEvent(assignment))
                        continue;
                    if (countsItself(name, assignment))
                        return false;
                    const bool isConstant = facts == 0 && assignment.mValue.mVariables.empty();
                    if (runsOnlyOnce(i))
                        remembers = remembers || !isConstant;
                    else if ((facts & Volatile) || (variable.mIsFloat && !isConstant))
                        return false;
                }
                // Other floats are timers and intermediate results
                return !variable.mIsFloat || remembers;
            }

            static bool isSettled(const Variable& variable)
            {
                return std::none_of(variable.mAssignments.begin(), variable.mAssignments.end(),
                    [](const Assignment& assignment) { return (assignment.mGuardFacts & (Event | PerPlayer)) != 0; });
            }

            static bool switchesByProximity(const Script& script)
            {
                bool on = false, off = false;
                for (const Command& command : script.mCommands)
                {
                    const bool turnsOn = command.mName == "enable" || command.mName == "unlock";
                    const bool turnsOff = command.mName == "disable" || command.mName == "lock";
                    if (!turnsOn && !turnsOff)
                        continue;
                    if ((command.mGuardFacts & (Event | PlayerItself)) || !(command.mGuardFacts & Proximity))
                        continue;
                    on = on || turnsOn;
                    off = off || turnsOff;
                }
                return on && off;
            }

            std::unordered_set<std::string> findStartedScripts() const
            {
                std::unordered_set<std::string> started;
                for (const Script& script : mScripts)
                {
                    for (const Command& command : script.mCommands)
                    {
                        if (command.mName == "startscript")
                            started.insert(command.mArgument);
                    }
                }
                return started;
            }

            // The scripts that run from the start, and the ones they start: those run on every client anyway
            std::unordered_set<std::string> findStartupScripts(const std::vector<std::string>& startupScripts) const
            {
                std::unordered_map<std::string_view, const Script*> byId;
                for (const Script& script : mScripts)
                {
                    if (!script.mIsDialogue)
                        byId[script.mId] = &script;
                }
                std::unordered_set<std::string> result;
                std::vector<std::string> open(startupScripts);
                while (!open.empty())
                {
                    const std::string id = std::move(open.back());
                    open.pop_back();
                    if (!result.insert(id).second)
                        continue;
                    const auto found = byId.find(id);
                    if (found == byId.end())
                        continue;
                    for (const Command& command : found->second->mCommands)
                    {
                        if (command.mName == "startscript")
                            open.push_back(command.mArgument);
                    }
                }
                return result;
            }

            static bool isAboutWorld(const Script& script, const Result& result)
            {
                // The cells players are in are fine: a shared script asks about every player's, see OpGetPCCell
                if (script.mNamesPlayer || script.mAsksPlayer || script.mReadsPlayerState
                    || (script.mFacts & PlayerItself))
                    return false;
                if (std::any_of(script.mCommands.begin(), script.mCommands.end(), changesPlayer))
                    return false;
                return std::none_of(script.mGlobalsRead.begin(), script.mGlobalsRead.end(), [&](const auto& name) {
                    const auto found = result.mGlobals.find(name);
                    return found != result.mGlobals.end() && found->second == GlobalScope::Personal;
                });
            }

            const std::function<bool(const std::string&)>& mIsGlobal;
            std::vector<Script> mScripts;
            std::unordered_map<std::string, Variable> mGlobals;
            std::unordered_set<std::string> mMemberWrites;
        };
    }

    Result analyse(const std::vector<Source>& sources, const std::function<bool(const std::string&)>& isGlobal,
        const std::vector<std::string>& startupScripts)
    {
        Analyser analyser(isGlobal);
        for (const Source& source : sources)
            analyser.parse(source);
        return analyser.evaluate(startupScripts);
    }
}
