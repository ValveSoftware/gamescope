#include <Lilypad/Core/Log.h>
#include <Lilypad/Core/Convar.h>

namespace lilypad::log
{

    LogScope log_assert{ "assert" };

    struct LogConVar
    {
        LogConVar(LogScope *scope, std::string_view name, LogLevel defaultPriority)
            : sName{ std::format("log_{}", name) }
            , sDescription{ std::format("Max logging priority for the {} channel. Valid options are: [ fatal, error, warning, info, debug ].", name) }
            , convar
            { sName, std::string(ToString(defaultPriority)), sDescription,
                [ scope ](ConVar<std::string> &cvar)
                {
                    scope->SetLevel(FromString(cvar));
                },
            }
        {

        }
        std::string sName;
        std::string sDescription;

        ConVar<std::string> convar;
    };

    LogScope::LogScope(std::string_view name, LogLevel maxLevel)
        : LogScope(name, name, maxLevel)
    {
    }

    LogScope::LogScope(std::string_view name, std::string_view prefix, LogLevel maxLevel)
        : m_name{ name }
        , m_prefix{ prefix }
        , m_maxLevel{ maxLevel }
        , m_convar{ std::make_unique<LogConVar>(this, name, maxLevel) }
    {
    }

    LogScope::~LogScope()
    {
    }

}
