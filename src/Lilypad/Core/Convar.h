#pragma once

#include <Lilypad/Utils/Dict.h>

namespace lilypad
{
    extern log::LogScope log_console;

    class ConCommand;

    class ConCommand
    {
        using ConCommandFunc = std::function<void(std::span<std::string_view>)>;

    public:
        ConCommand(std::string_view name, std::string_view description, ConCommandFunc func);
        ~ConCommand();

        void Invoke(std::span<std::string_view> args = {})
        {
            if (m_func)
                m_func(args);
        }

        // Calls it with space separated args.
        void CallWithArgString(std::string_view args)
        {
            std::vector<std::string_view> splitArgs;
            splitArgs.push_back(m_name);
            Split(splitArgs, args, " ");

            Invoke(splitArgs);
        }

        static bool Exec(std::span<std::string_view> args = {});
        static bool Exec(std::string_view args)
        {
            std::vector<std::string_view> splitArgs;
            Split(splitArgs, args, " ");

            return Exec(splitArgs);
        }

        std::string_view GetName() const { return m_name; }
        std::string_view GetDescription() const { return m_description; }

        static Dict<ConCommand *>& GetCommands();
    protected:
        std::string_view m_name;
        std::string_view m_description;
        ConCommandFunc m_func;
    };

    template <typename T>
    class ConVar : public ConCommand
    {
        using ConVarCallbackFunc = std::function<void(ConVar<T> &)>;
    public:
        ConVar(std::string_view name, T defaultValue = T{}, std::string_view description = "", ConVarCallbackFunc func = nullptr, bool runCallbackAtStartup = false)
            : ConCommand(name, description, [this](std::span<std::string_view> args){ this->InvokeFunc(args); })
            , m_value{ defaultValue }
            , m_callback{ func }
        {
            if (runCallbackAtStartup)
            {
                RunCallback();
            }
        }

        const T& Get() const
        {
            return m_value;
        }

        template <typename J>
        void SetValue(const J &newValue)
        {
            m_value = T{ newValue };

            RunCallback();
        }

        void RunCallback()
        {
            if (!m_inCallback && m_callback)
            {
                m_inCallback = true;
                m_callback(*this);
                m_inCallback = false;
            }
        }

        template <typename J>
        ConVar<T>& operator =(const J &newValue) { SetValue<J>(newValue); return *this; }

        operator T() const { return m_value; }

        // SFINAE for std::string...
        operator std::string_view() const { return m_value; }

        template <typename J> bool operator == (const J &other) const { return m_value ==  other; }
        template <typename J> bool operator != (const J &other) const { return m_value !=  other; }
        template <typename J> auto operator <=>(const J &other) const { return m_value <=> other; }

        template <typename J>  bool operator == (const ConVar<J> &other) const { return *this ==  other.Get(); }
        template <typename J>  bool operator != (const ConVar<J> &other) const { return *this !=  other.Get(); }
        template <typename J>  auto operator <=>(const ConVar<J> &other) const { return *this <=> other.Get(); }

        T  operator | (T other) { return m_value | other; }
        T &operator |=(T other) { return m_value |= other; }
        T  operator & (T other) { return m_value & other; }
        T &operator &=(T other) { return m_value &= other; }

        void InvokeFunc(std::span<std::string_view> args)
        {
            if (args.size() == 1)
            {
                log_info(console, "{}: {}\n{}", m_name, ToString(m_value), m_description);
                return;
            }

            if (args.size() != 2)
                return;

            if constexpr (std::is_enum<T>::value)
            {
                using Underlying = std::underlying_type<T>::type;
                std::optional<Underlying> result = Parse<Underlying>(args[1]);
                SetValue(result ? static_cast<T>(*result) : T{});
            }
            else if constexpr (std::is_integral<T>::value || std::is_floating_point<T>::value)
            {
                std::optional<T> result = Parse<T>(args[1]);
                SetValue(result ? *result : T{});
            }
            else
            {
                SetValue(args[1]);
            }
        }
    private:
        T m_value{};
        ConVarCallbackFunc m_callback;
        bool m_inCallback = false;
    };

}
