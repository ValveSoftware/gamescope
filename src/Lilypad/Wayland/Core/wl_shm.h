#pragma once

#include <Lilypad/Utils/ShmPool.h>
#include <Lilypad/Utils/Fd.h>
#include <Lilypad/Wayland/Utils/WaylandProtocol.h>
#include <Lilypad/Wayland/Core/wl_buffer.h>

namespace lilypad
{

    inline u32 WlShmFormatToDrm( wl_shm_format fmt )
    {
        switch (fmt)
        {
            case WL_SHM_FORMAT_XRGB8888:
                return DRM_FORMAT_XRGB8888;
            case WL_SHM_FORMAT_ARGB8888:
                return DRM_FORMAT_ARGB8888;
            default:
                return static_cast<u32>( fmt );
        }
    }

    inline wl_shm_format DrmFormatToWlShm( u32 fmt )
    {
        switch (fmt)
        {
            case DRM_FORMAT_XRGB8888:
                return WL_SHM_FORMAT_XRGB8888;
            case DRM_FORMAT_ARGB8888:
                return WL_SHM_FORMAT_ARGB8888;
            default:
                return static_cast<wl_shm_format>( fmt );
        }
    }

    inline u32 ShmFormatBytesPerPixel( u32 drmFormat )
    {
        switch (drmFormat)
        {
            case DRM_FORMAT_R8:
                return 1;
            case DRM_FORMAT_RGB565:
            case DRM_FORMAT_BGR565:
            case DRM_FORMAT_RGBX4444:
            case DRM_FORMAT_RGBA4444:
            case DRM_FORMAT_BGRX4444:
            case DRM_FORMAT_BGRA4444:
            case DRM_FORMAT_RGBX5551:
            case DRM_FORMAT_RGBA5551:
            case DRM_FORMAT_BGRX5551:
            case DRM_FORMAT_BGRA5551:
            case DRM_FORMAT_XRGB1555:
            case DRM_FORMAT_ARGB1555:
            case DRM_FORMAT_R16:
            case DRM_FORMAT_R16F:
            case DRM_FORMAT_GR88:
                return 2;
            case DRM_FORMAT_RGB888:
            case DRM_FORMAT_BGR888:
                return 3;
            case DRM_FORMAT_ARGB8888:
            case DRM_FORMAT_XRGB8888:
            case DRM_FORMAT_ABGR8888:
            case DRM_FORMAT_XBGR8888:
            case DRM_FORMAT_RGBA8888:
            case DRM_FORMAT_RGBX8888:
            case DRM_FORMAT_BGRA8888:
            case DRM_FORMAT_BGRX8888:
            case DRM_FORMAT_ARGB2101010:
            case DRM_FORMAT_XRGB2101010:
            case DRM_FORMAT_ABGR2101010:
            case DRM_FORMAT_XBGR2101010:
            case DRM_FORMAT_R32F:
            case DRM_FORMAT_GR1616:
            case DRM_FORMAT_GR1616F:
                return 4;
            case DRM_FORMAT_BGR161616:
            case DRM_FORMAT_BGR161616F:
                return 6;
            case DRM_FORMAT_ABGR16161616:
            case DRM_FORMAT_XBGR16161616:
            case DRM_FORMAT_ABGR16161616F:
            case DRM_FORMAT_XBGR16161616F:
            case DRM_FORMAT_GR3232F:
                return 8;
            case DRM_FORMAT_BGR323232F:
                return 12;
            case DRM_FORMAT_ABGR32323232F:
                return 16;
            default:
                return 0;
        }
    }

    class WlShmPool : public WaylandResource
    {
    public:
		WL_PROTO_DEFINE( wl_shm_pool, 2 );
        WlShmPool(WaylandResourceDesc desc, std::shared_ptr<ShmPool> pool)
            : WaylandResource{ desc }
            , m_pool{ std::move(pool) }
        {
        }

        ~WlShmPool()
        {
        }

        void wire_create_buffer(u32 id, i32 offset, i32 width, i32 height, i32 stride, u32 format)
        {
            // A pool never shrinks, so the bounds hold for the buffer's life.
            if (offset < 0 || width <= 0 || height <= 0 || stride < width ||
                u64(offset) + u64(stride) * u64(height) > u64(m_pool->GetSize()))
            {
                wl_resource_post_error(m_resource, WL_SHM_ERROR_INVALID_STRIDE,
                    "invalid offset, size or stride (%d, %dx%d, %d)", offset, width, height, stride);
                return;
            }

            const Rc<IShmFormatProvider> &provider = GetDisplay()->GetShmFormatProvider();
            assert(provider);

            u32 drmFormat = WlShmFormatToDrm(static_cast<wl_shm_format>(format));
            u32 bpp = ShmFormatBytesPerPixel(drmFormat);
            if (static_cast<u32>(DrmFormatToWlShm(drmFormat)) != format ||
                !provider->SupportsShmFormat(drmFormat) || bpp == 0)
            {
                wl_resource_post_error(m_resource, WL_SHM_ERROR_INVALID_FORMAT, "unsupported format 0x%08x", format);
                return;
            }

            if (stride % static_cast<i32>(bpp) != 0 || static_cast<u64>(stride) < static_cast<u64>(width) * bpp)
            {
                wl_resource_post_error(m_resource, WL_SHM_ERROR_INVALID_STRIDE, "invalid stride (%d)", stride);
                return;
            }

            ShmTextureAttributes attributes =
            {
                .pool = m_pool,
                .offset = static_cast<u32>( offset ),
                .width = static_cast<u32>( width ),
                .height = static_cast<u32>( height ),
                .stride = static_cast<u32>( stride ),
                .format = drmFormat,
            };
            WaylandResource::Create<WlBuffer>( GetClient(), 1, id, std::move(attributes) );
        }

        void wire_resize(i32 size)
        {
            if (size <= 0 || size < m_pool->GetSize())
            {
                wl_resource_post_error(m_resource, WL_SHM_ERROR_INVALID_STRIDE, "shrinking pool invalid");
                return;
            }

            if (!m_pool->Resize(size))
                wl_resource_post_error(m_resource, WL_SHM_ERROR_INVALID_FD, "failed to resize pool");
        }

    private:
        std::shared_ptr<ShmPool> m_pool;
    };

	inline const struct wl_shm_pool_interface WlShmPool::Implementation =
	{
	    WL_PROTO_WIRE( WlShmPool, create_buffer ),
        WL_PROTO_DESTROY(destroy),
        WL_PROTO_WIRE( WlShmPool, resize ),
	};


    class WlShm : public WaylandResource
    {
    public:
		WL_PROTO_DEFINE( wl_shm, 2 );
		WlShm(WaylandResourceDesc desc)
            : WaylandResource(desc)
        {
            const Rc<IShmFormatProvider> &provider = GetDisplay()->GetShmFormatProvider();
            assert(provider);

            for (u32 drmFormat : provider->GetSupportedShmFormats())
            {
                if (ShmFormatBytesPerPixel(drmFormat) == 0)
                    continue;
                wl_shm_send_format(m_resource, DrmFormatToWlShm(drmFormat));
            }
        }

        void wire_create_pool(u32 id, i32 wire_fd, i32 size)
        {
            Fd fd = Fd{ wire_fd };

            if (size <= 0)
            {
                wl_resource_post_error(m_resource, WL_SHM_ERROR_INVALID_STRIDE, "invalid size (%d)", size);
                return;
            }

            std::shared_ptr<ShmMapping> mapping = ShmMapping::Create(*fd, size);
            if (!mapping)
            {
                wl_resource_post_error(m_resource, WL_SHM_ERROR_INVALID_FD, "failed mmap for fd: %d: %s", *fd, strerror(errno));
                return;
            }

            WaylandResource::Create<WlShmPool>(GetClient(), m_version, id, std::make_shared<ShmPool>(std::move(fd), std::move(mapping)));
        }
    };

	inline const struct wl_shm_interface WlShm::Implementation =
	{
	    WL_PROTO_WIRE( WlShm, create_pool ),
        WL_PROTO_DESTROY(release),
	};

}
