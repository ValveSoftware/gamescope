#pragma once

#include <cstdint>
#include <sys/stat.h>

#include <Lilypad/DRM/Include.h>

#include <Lilypad/Core/Log.h>
#include <Lilypad/Utils/Fd.h>
#include <Lilypad/Utils/SmallVector.h>

namespace lilypad
{

    inline log::LogScope log_dmabuf{ "dmabuf" };

    struct DmabufPlane
    {
        u32 offset = 0u;
        u32 stride = 0u;
        CopyableFd fd;
    };

    struct DmabufAttributes
    {
        static constexpr u32 MaxPlanes = 4u;

        u32 width = 1u;
        u32 height = 1u;
        u32 depth = 1u;
        u32 mipLevels = 1u;
        u32 arrayLayers = 1u;
        u32 sampleCount = 1u;
        u32 format = DRM_FORMAT_INVALID;
        uint64_t modifier = DRM_FORMAT_MOD_INVALID;

        u32 planeCount = 0u;
        DmabufPlane plane[MaxPlanes];

        bool HasPlanes() const { return planeCount != 0u; }

        bool AllPlanesEqual() const
        {
            if (planeCount <= 1)
                return true;

            struct stat firstStat;
            if (fstat(plane[0].fd, &firstStat) != 0)
            {
                log_err(dmabuf, "fstat failed");
                return false;
            }

            for (u32 i = 1; i < planeCount; i++)
            {
                struct stat planeStat;
                if (fstat(plane[i].fd, &planeStat) != 0)
                {
                    log_err(dmabuf, "fstat failed");
                    return false;
                }
                if (planeStat.st_ino != firstStat.st_ino)
                    return false;
            }

            return true;
        }
    };

}
