#pragma once

#include <cstdint>

#include <string>
#include <string_view>
#include <vector>
#include <optional>

namespace lilypad
{

    template <typename T>
    inline std::string ToString(const T &thing)
    {
        return std::to_string(thing);
    }

    template <>
    inline std::string ToString(const std::string &thing)
    {
        return thing;
    }

    template <>
    inline std::string ToString(const std::string_view &thing)
    {
        return std::string(thing);
    }

    template <typename T>
    inline std::optional<T> Parse(std::string_view chars)
    {
        T obj;
        auto result = std::from_chars(chars.begin(), chars.end(), obj);
        if (result.ec == std::errc{})
            return obj;
        else
            return std::nullopt;
    }

    template <>
    inline std::optional<bool> Parse(std::string_view chars)
    {
        std::optional<u32> oNumber = Parse<u32>(chars);
        if (oNumber)
            return !!*oNumber;

        if (chars == "true")
            return true;
        else
            return false;
    }

    inline void Split(std::vector<std::string_view> &tokens, std::string_view string, std::string_view delims = " ")
    {
        size_t end = 0;
        for (size_t start = 0; start < string.size() && end != std::string_view::npos; start = end + 1)
        {
            end = string.find_first_of(delims, start);

            if (start != end)
                tokens.emplace_back(string.substr(start, end-start));
        }
    }

    inline std::vector<std::string_view> Split(std::string_view string, std::string_view delims = " ")
    {
        std::vector<std::string_view> tokens;
        Split(tokens, string, delims);
        return tokens;
    }

    inline std::string ToUpper( std::string_view str )
	{
		std::string s = std::string( str );
		std::transform( s.begin(), s.end(), s.begin(), []( auto c ) { return std::toupper( c ); } );
		return s;
	}


}
