#pragma once

#include <Lilypad/Core/Types.h>
#include <Lilypad/Utils/Likely.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

namespace lilypad::log
{

    enum LogLevel
    {
        Fatal,
        Error,
        Warning,
        Info,
        Debug,

        Count
    };

    constexpr std::string_view ToString(LogLevel level)
    {
        switch (level)
        {
            case Fatal:   return "fatal";
            case Error:   return "error";
            case Warning: return "warning";
            default:
            case Info:    return "info";
            case Debug:   return "debug";
        }
    }

    constexpr LogLevel FromString(std::string_view scope)
    {
        if (scope == "fatal")
            return Fatal;
        else if (scope == "error")
            return Error;
        else if (scope == "warning")
            return Warning;
        else if (scope == "debug")
            return Debug;
        else
            return Info;
    }

    constexpr std::string_view ToPrint(LogLevel level)
    {
        switch (level)
        {
            case Fatal:		return "\e[38;2;0;0;0;48;2;255;0;0m" "Fatal " "\e[0m";
            case Error:		return "\e[0;31m" "Error " "\e[0m";
            case Warning:	return " \e[0;33m" "Warn " "\e[0m";
            default:
            case Info:		return " \e[0;34m" "Info " "\e[0m";
            case Debug:		return "\e[0;35m" "Debug " "\e[0m";
        }
    }

    struct LogConVar;

    template <typename... Args>
    void print_log(std::string_view file, int line, LogLevel level, std::string_view prefix, std::format_string<Args...> fmt, Args&&... args)
    {
        std::string msg = std::format(std::move(fmt), std::forward<Args>(args)...);
        //std::print(stderr, "{} {}: {}\n", ToPrint(level), prefix, msg);
        int spaceCount = std::max(13 - int(prefix.length()), 0);
        std::string out = std::format("{}| {}{:>{}}| {} \e[0;90m({}:{})\e[0m", ToPrint(level), prefix, ' ', spaceCount, msg, file, line);
        std::cout << out << std::endl;
    }

    class LogScope
    {
    public:
        LogScope(std::string_view name, LogLevel maxLevel = log::Info);
        LogScope(std::string_view name, std::string_view prefix, LogLevel maxLevel = log::Info);
        ~LogScope();

        bool Enabled(LogLevel level) const
        {
            return level <= m_maxLevel;
        }

        void SetLevel(LogLevel level)
        {
            m_maxLevel = level;
        }

        template <typename... Args>
        void log(std::string_view file, int line, LogLevel level, std::format_string<Args...> fmt, Args&&... args)
        {
            if (!Enabled(level))
                return;

            print_log(file, line, level, m_prefix, std::move(fmt), std::forward<Args>(args)...);
        }

    private:
        std::string_view m_name;
        std::string_view m_prefix;

        LogLevel m_maxLevel = lilypad::log::Info;

        std::unique_ptr<LogConVar> m_convar;
    };

    namespace util
    {
        template <typename T, size_t S>
        constexpr size_t GetFileNameOffset(const T (& str)[S], size_t i = S - 1)
        {
            return (str[i] == '/' || str[i] == '\\') ? i + 1 : (i > 0 ? GetFileNameOffset(str, i - 1) : 0);
        }

        template <typename T>
        constexpr size_t GetFileNameOffset(T (& str)[1])
        {
            return 0;
        }
    }

    #define log_generic(scope, level, ...) \
        (log_ ## scope).log((&__FILE__[::lilypad::log::util::GetFileNameOffset(__FILE__)]), (__LINE__), (level), __VA_ARGS__)
    #define log_debug(scope, ...) log_generic(scope, ::lilypad::log::Debug, __VA_ARGS__)
    #define log_info(scope, ...) log_generic(scope, ::lilypad::log::Info, __VA_ARGS__)
    #define log_warn(scope, ...) log_generic(scope, ::lilypad::log::Warning, __VA_ARGS__)
    #define log_err(scope, ...) log_generic(scope, ::lilypad::log::Error, __VA_ARGS__)
    #define log_fatal(scope, ...) log_generic(scope, ::lilypad::log::Fatal, __VA_ARGS__)

    template <typename T>
    inline bool CheckImpl(LogScope &scope, T x, std::string_view file, int line, std::string_view expr)
    {
        if (likely(!!(x)))
            return true;

        scope.log(file, line, Error, "{} failed!", expr);
        return false;
    }

    template <typename T>
    inline bool CheckImpl(LogScope &scope, T x, T eq, std::string_view file, int line, std::string_view expr, std::string_view eq_str)
    {
        if (likely(x == eq))
            return true;

        scope.log(file, line, Error, "{} did not return {}!", expr, eq_str);
        return false;
    }

    #define check_eq(scope, x, eq) \
        CheckImpl((log_ ## scope), (x), (eq), (&__FILE__[::lilypad::log::util::GetFileNameOffset(__FILE__)]), (__LINE__), #x, #eq)

    // non-fatal assert with nice logging
    #define lilypad_check(scope, x) \
        CheckImpl((log_ ## scope), (x), (&__FILE__[::lilypad::log::util::GetFileNameOffset(__FILE__)]), (__LINE__), #x)

    #define check(scope, x) lilypad_check(scope, x)

    extern LogScope log_assert;

    template <typename T>
    inline void AssertImpl(LogScope &scope, T x, std::string_view file, int line, std::string_view expr)
    {
        if (likely(!!x))
            return;

        scope.log(file, line, Fatal, "Assertion `{}` failed!", expr);
        fflush(stderr);
        abort();
        return;
    }

    #define lilypad_assert(x) \
        AssertImpl((::lilypad::log::log_assert), (x), (&__FILE__[::lilypad::log::util::GetFileNameOffset(__FILE__)]), (__LINE__), #x)
}

#include <Lilypad/Core/Assert.h>
