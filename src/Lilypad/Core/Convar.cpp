#include <Lilypad/Core/Convar.h>

namespace lilypad
{
    log::LogScope log_console{ "console" };

    ConCommand::ConCommand(std::string_view name, std::string_view description, ConCommandFunc func)
        : m_name{ name }
        , m_description{ description }
        , m_func{ func }
    {
        assert(!GetCommands().contains(name));
        GetCommands()[ std::string(name) ] = this;
    }

    ConCommand::~ConCommand()
    {
        GetCommands().erase(GetCommands().find(m_name));
    }

    bool ConCommand::Exec(std::span<std::string_view> args)
    {
        if (args.size() < 1)
        {
            log_warn(console, "No command specified.");
            return false;
        }

        std::string_view commandName = args[0];
        auto iter = GetCommands().find(commandName);
        if (iter == GetCommands().end())
        {
            log_warn(console, "Command not found.");
            return false;
        }

        iter->second->Invoke(args);
        return true;
    }

    Dict<ConCommand *>& ConCommand::GetCommands()
    {
        static Dict<ConCommand *> s_Commands;
        return s_Commands;
    }

    static ConCommand cc_help("help", "List all convars and commands",
    [](std::span<std::string_view> args)
    {
        auto &commands = ConCommand::GetCommands();

        struct CommandHelp { std::string_view name; std::string_view desc; };
        std::vector<CommandHelp> commandHelps;
        for (auto &command : commands)
            commandHelps.emplace_back(command.second->GetName(), command.second->GetDescription());
        std::sort(commandHelps.begin(), commandHelps.end(),
            [](const CommandHelp &a, const CommandHelp &b)
            {
                return a.name < b.name;
            });

        for (auto &help : commandHelps)
        {
            log_info(console, "{}: {}", help.name, help.desc);
        }
    });

    static ConCommand cc_version("version", "Print current version",
    [](std::span<std::string_view> args)
    {
        // TODO
        //PrintVersion();
    });
}
