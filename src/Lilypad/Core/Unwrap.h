#pragma once

namespace lilypad
{

    template <typename T, typename J>
    T Unwrap(std::expected<T, J> &expected)
    {
        assert(expected);
        return std::move(*expected);
    }

    template <typename T, typename J>
    T &&Unwrap(std::expected<T, J> &&expected)
    {
        assert(expected);
        return std::move(*expected);
    }

}
