#pragma once

#include <iterator>
#include <span>
#include <vector>

namespace lilypad
{
    template <typename TObj>
    constexpr TObj *Begin(std::span<TObj> span)
    {
        return span.data();
    }

    template <typename TObj>
    constexpr TObj *End(std::span<TObj> span)
    {
        return Begin(span) + span.size();
    }

    template <typename TObj>
    constexpr const TObj *Begin(const std::vector<TObj> &vec)
    {
        return vec.data();
    }

    template <typename TObj>
    constexpr const TObj *End(const std::vector<TObj> &vec)
    {
        return Begin(vec) + vec.size();
    }

    template <typename TIter, typename TObj>
    constexpr TIter FindSimple(TIter first, TIter end, const TObj &obj)
    {
        while (first != end && *first != obj)
            ++first;

        return first;
    }

    template <typename TIter, typename TObj>
    constexpr TIter FindByFour(TIter first, TIter end, const TObj &obj)
    {
        typename std::iterator_traits< TIter >::difference_type trips = (end - first) >> 2;

        while (trips-- > 0)
        {
            if (first[0] == obj)
                return first + 0;

            if (first[1] == obj)
                return first + 1;

            if (first[2] == obj)
                return first + 2;

            if (first[3] == obj)
                return first + 3;

            first += 4;
        }

        switch (end - first)
        {
            case 3:
            {
                if (first[0] == obj)
                    return first + 0;

                if (first[1] == obj)
                    return first + 1;

                if (first[2] == obj)
                    return first + 2;

                return end;
            }
            case 2:
            {
                if (first[0] == obj)
                    return first + 0;

                if (first[1] == obj)
                    return first + 1;

                return end;
            }
            case 1:
            {
                if (first[0] == obj)
                    return first + 0;

                return end;
            }
            case 0:
            {
                return end;
            }
            default:
            {
                __builtin_unreachable();
            }
        }
    }

    template <typename TIter, typename TObj>
    constexpr TIter Find(TIter first, TIter end, const TObj &obj)
    {
        return FindSimple(first, end, obj);
    }

    template <typename TObj>
    constexpr TObj *Find(std::span<TObj> span, const TObj &obj)
    {
        return Find(Begin(span), End(span), obj);
    }

    template <typename TObj>
    constexpr const TObj *Find(const std::vector<TObj> &vec, const TObj &obj)
    {
        return Find(Begin(vec), End(vec), obj);
    }

    template <typename TIter, typename TObj>
    constexpr bool ContainsShortcut(TIter first, TIter end, const TObj &obj)
    {
        return Find(first, end, obj) != end;
    }

    template <typename TIter, typename TObj>
    constexpr bool ContainsNoShortcut(TIter first, TIter end, const TObj &obj)
    {
        bool found = false;

        typename std::iterator_traits< TIter >::difference_type trips = (end - first) >> 2;

        while (trips-- > 0)
        {
            found |= first[0] == obj ||
                     first[1] == obj ||
                     first[2] == obj ||
                     first[3] == obj;

            first += 4;
        }

        switch (end - first)
        {
            case 3:
            {
                found |= first[0] == obj ||
                         first[1] == obj ||
                         first[2] == obj;
                break;
            }
            case 2:
            {
                found |= first[0] == obj ||
                         first[1] == obj;
                break;
            }
            case 1:
            {
                found |= first[0] == obj;
                break;
            }
            case 0:
            {
                break;
            }
            default:
            {
                __builtin_unreachable();
            }
        }

        return found;
    }

    template <typename TIter, typename TObj>
    constexpr bool Contains(TIter first, TIter end, const TObj &obj)
    {
        return ContainsNoShortcut(first, end, obj);
    }

    template <typename TSpanObj, typename TObj>
    constexpr bool Contains(std::span<TSpanObj> span, const TObj &obj)
    {
        return Contains(Begin(span), End(span), obj);
    }

    template <typename TVectorObj, typename TObj>
    constexpr bool Contains(const std::vector<TVectorObj> &vec, const TObj &obj)
    {
        return Contains(Begin(vec), End(vec), obj);
    }

}
