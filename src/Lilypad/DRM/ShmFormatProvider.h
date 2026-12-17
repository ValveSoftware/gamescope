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

    using ShmFormatSet = std::unordered_set<u32>;

    class IShmFormatProvider : public IRcObject
    {
    public:
        virtual const ShmFormatSet &GetSupportedShmFormats() const = 0;

        bool SupportsShmFormat( u32 drmFormat ) const
        {
            const ShmFormatSet &formats = this->GetSupportedShmFormats();
            return formats.contains( drmFormat );
        }

        static inline const ShmFormatSet k_NullShmFormatSet = {};
    };

}
