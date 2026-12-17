#pragma once

namespace lilypad
{

    template <template <typename> class Derived, typename T>
    class Unit
    {
        template <template <typename> class, typename>
        friend class Unit;

    public:
        using Type = T;

        constexpr Unit() = default;

        constexpr explicit Unit( T value )
            : m_value{ value }
        {
        }

        constexpr Unit( const Unit &value ) = default;

        template <typename U>
        constexpr explicit Unit( const Unit<Derived, U> &value )
            : m_value{ T{ value.m_value } }
        {
        }

        constexpr explicit operator T() const
        {
            return m_value;
        }

        constexpr bool operator==( const Unit &other ) const
        {
            return m_value == other.m_value;
        }

        constexpr bool operator!=( const Unit &other ) const
        {
            return !operator==( other );
        }

        constexpr bool operator<( const Unit &other ) const
        {
            return m_value < other.m_value;
        }

        constexpr bool operator>( const Unit &other ) const
        {
            return m_value > other.m_value;
        }

        constexpr bool operator<=( const Unit &other ) const
        {
            return !operator>( other );
        }

        constexpr bool operator>=( const Unit &other ) const
        {
            return !operator<( other );
        }

        constexpr Unit operator-() const
        {
            return Unit{ -m_value };
        }

        constexpr Unit &operator+=( const Unit &other )
        {
            m_value += other.m_value;
            return *this;
        }

        constexpr Unit operator+( const Unit &other ) const
        {
            return Unit{ m_value + other.m_value };
        }

        constexpr Unit &operator-=( const Unit &other )
        {
            m_value -= other.m_value;
            return *this;
        }

        constexpr Unit operator-( const Unit &other ) const
        {
            return Unit{ m_value - other.m_value };
        }

        constexpr Unit &operator*=( T number )
        {
            m_value *= number;
            return *this;
        }

        constexpr Unit operator*( T number ) const
        {
            return Unit{ m_value * number };
        }

        constexpr Unit &operator/=( T number )
        {
            m_value /= number;
            return *this;
        }

        constexpr Unit operator/( T number ) const
        {
            return Unit{ m_value / number };
        }

        constexpr T operator/( const Unit &other ) const
        {
            return m_value / other.m_value;
        }

    protected:
        T m_value = T{};
    };

    template <template <typename> class Derived, typename T>
    constexpr Unit<Derived, T> operator*( typename std::common_type<T>::type number, const Unit<Derived, T> &value )
    {
        return value * number;
    }


} // namespace lilypad
