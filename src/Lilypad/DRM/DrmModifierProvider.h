#pragma once

#include <Lilypad/Core/Types.h>
#include <Lilypad/Utils/Rc.h>

#include <unordered_map>
#include <unordered_set>
#include <span>
#include <algorithm>
#include <ranges>

namespace lilypad
{

    using DrmModifierSet = std::unordered_set<uint64_t>;
    using DrmFormatModifierSet = std::unordered_map<u32, DrmModifierSet>;

    class IDrmModifierProvider : public IRcObject
    {
    public:
        virtual const DrmFormatModifierSet &GetSupportedDrmModifiers() const = 0;

        const DrmModifierSet &GetSupportedDrmModifiers( u32 drmFormat ) const
        {
            const DrmFormatModifierSet &modifiers = this->GetSupportedDrmModifiers();

            auto iter = modifiers.find( drmFormat );
            if ( iter == modifiers.end() )
                return k_NullModifierSet;

            return iter->second;
        }

        bool SupportsDrmFormat( u32 drmFormat ) const
        {
            const DrmModifierSet &modifiers = this->GetSupportedDrmModifiers( drmFormat );
            return !modifiers.empty();
        }

        bool SupportsDrmModifier( u32 drmFormat, uint64_t modifier ) const
        {
            const DrmModifierSet &modifiers = this->GetSupportedDrmModifiers( drmFormat );
            return modifiers.contains( modifier );
        }

        static DrmFormatModifierSet Intersect(std::span<const DrmFormatModifierSet> maps)
        {
            if (maps.empty())
                return {};
            if (maps.size() == 1)
                return maps[0];

            DrmFormatModifierSet result;
            auto rest = maps.subspan(1);
            for (const auto& [key, values] : maps[0])
            {
                if (!std::ranges::all_of(rest, [&](const auto& m) { return m.contains(key); }))
                    continue;

                std::unordered_set<uint64_t> intersection = values;
                for (const auto& m : rest)
                {
                    std::erase_if(intersection, [&](auto val) { return !m.at(key).contains(val); });
                    if (intersection.empty())
                        break;
                }

                if (!intersection.empty())
                    result[key] = std::move(intersection);
            }

            return result;
        }

        static inline const DrmFormatModifierSet k_NullFormatModifierSet = {};
        static inline const DrmModifierSet k_NullModifierSet = {};
    };

}
