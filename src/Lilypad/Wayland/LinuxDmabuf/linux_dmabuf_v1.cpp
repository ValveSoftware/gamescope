#include <Lilypad/Wayland/LinuxDmabuf/linux_dmabuf_v1.h>

#include <cinttypes>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace lilypad
{

    //////////////////////
    // LinuxBufferParmsV1
    //////////////////////

    void LinuxBufferParmsV1::wire_add(i32 fd, u32 plane_idx, u32 offset, u32 stride, u32 modifier_hi, u32 modifier_lo)
    {
        if (m_used)
        {
            wl_resource_post_error(m_resource,
                ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                "params were already used to create a wl_buffer");
            close(fd);
            return;
        }

        if (plane_idx >= DmabufAttributes::MaxPlanes)
        {
            wl_resource_post_error(m_resource,
                ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX,
                "plane idx out of range %u > %u", plane_idx, DmabufAttributes::MaxPlanes);
            close(fd);
            return;
        }

        if (Fd::IsValid(m_attributes.plane[plane_idx].fd))
        {
            wl_resource_post_error(m_resource,
                ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET,
                "a dmabuf fd was already added for this plane");
            close(fd);
            return;
        }

        uint64_t modifier = ToUint64(modifier_hi, modifier_lo);
        if (m_attributes.HasPlanes() && m_attributes.modifier != modifier)
        {
            wl_resource_post_error(m_resource,
                ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                "modifier did not match that of other planes");
            close(fd);
            return;
        }

        m_attributes.modifier = modifier;
        m_attributes.planeCount = std::max(m_attributes.planeCount, plane_idx + 1);
        m_attributes.plane[plane_idx] = DmabufPlane
        {
            .offset = offset,
            .stride = stride,
            .fd     = CopyableFd{ fd },
        };
    }

    bool LinuxBufferParmsV1::Validate(i32 width, i32 height, u32 format, u32 flags, bool allowFailed, bool *outFailed) const
    {
        if (outFailed)
            *outFailed = false;

        if (m_used)
        {
            wl_resource_post_error(m_resource,
                ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                "params were already used to create a wl_buffer");
            return false;
        }

        if (!m_attributes.HasPlanes())
        {
            wl_resource_post_error(m_resource,
                ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
                "no dmabuf planes were added");
            return false;
        }

        for (u32 i = 0; i < m_attributes.planeCount; i++)
        {
            if (!Fd::IsValid(m_attributes.plane[i].fd))
            {
                wl_resource_post_error(m_resource,
                    ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
                    "missing dmabuf plane %u", i);
                return false;
            }
        }

        if (!zwp_linux_buffer_params_v1_flags_is_valid(flags, m_version))
        {
            wl_resource_post_error(m_resource,
                ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                "unknown flags 0x%x", flags);
            return false;
        }

        if (width <= 0 || height <= 0)
        {
            wl_resource_post_error(m_resource,
                ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS,
                "invalid dimensions %dx%d", width, height);
            return false;
        }

        const Rc<IDrmModifierProvider> &provider = GetDisplay()->GetDrmModifierProvider();
        bool supported = m_attributes.modifier == DRM_FORMAT_MOD_INVALID
            ? (provider && provider->SupportsDrmFormat(format))
            : (provider && provider->SupportsDrmModifier(format, m_attributes.modifier));
        if (!supported)
        {
            if (allowFailed)
            {
                if (outFailed)
                    *outFailed = true;
                return false;
            }

            wl_resource_post_error(m_resource,
                ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                "unsupported format 0x%08x with modifier 0x%016" PRIx64, format, m_attributes.modifier);
            return false;
        }

        for (u32 i = 0; i < m_attributes.planeCount; i++)
        {
            const DmabufPlane &plane = m_attributes.plane[i];

            if (plane.stride == 0)
            {
                wl_resource_post_error(m_resource,
                    ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS,
                    "invalid stride %u for plane %u", plane.stride, i);
                return false;
            }

            if (u64(plane.offset) + u64(plane.stride) * u64(height) > UINT32_MAX)
            {
                wl_resource_post_error(m_resource,
                    ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS,
                    "size overflow for plane %u", i);
                return false;
            }

            // Some dmabufs don't support seeking to query size.
            off_t size = lseek(*plane.fd, 0, SEEK_END);
            if (size == -1)
                continue;

            if (plane.offset > size)
            {
                wl_resource_post_error(m_resource,
                    ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS,
                    "invalid offset %u for plane %u", plane.offset, i);
                return false;
            }

            if (u64(plane.offset) + plane.stride > u64(size))
            {
                wl_resource_post_error(m_resource,
                    ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS,
                    "invalid stride %u for plane %u", plane.stride, i);
                return false;
            }

            // Later planes can be subsampled, so only the first has a known height.
            if (i == 0 && u64(plane.offset) + u64(plane.stride) * u64(height) > u64(size))
            {
                wl_resource_post_error(m_resource,
                    ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS,
                    "invalid stride or height for plane %u", i);
                return false;
            }
        }

        return true;
    }

    WlBuffer *LinuxBufferParmsV1::CreateBuffer(u32 buffer_id, i32 width, i32 height, u32 format)
    {
        m_attributes.width = width;
        m_attributes.height = height;
        m_attributes.format = format;

        return WaylandResource::Create<WlBuffer>(GetClient(), 1, buffer_id, std::move(m_attributes));
    }

    void LinuxBufferParmsV1::wire_create(i32 width, i32 height, u32 format, u32 flags)
    {
        bool failed = false;
        if (!Validate(width, height, format, flags, m_version < 4, &failed))
        {
            if (failed)
            {
                m_used = true;
                zwp_linux_buffer_params_v1_send_failed(m_resource);
            }
            return;
        }

        m_used = true;

        if (flags)
        {
            zwp_linux_buffer_params_v1_send_failed(m_resource);
            return;
        }

        WlBuffer *buffer = CreateBuffer(0, width, height, format);
        if (!buffer)
            return;

        zwp_linux_buffer_params_v1_send_created(m_resource, buffer->GetResource());
    }

    void LinuxBufferParmsV1::wire_create_immed(u32 buffer_id, i32 width, i32 height, u32 format, u32 flags)
    {
        if (!Validate(width, height, format, flags))
            return;

        m_used = true;

        if (flags)
        {
            wl_resource_post_error(m_resource,
                ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
                "unsupported flags 0x%x", flags);
            return;
        }

        CreateBuffer(buffer_id, width, height, format);
    }

    /////////////////////////
    // LinuxDmabufFeedbackV1
    /////////////////////////

    struct DmabufFormatTableEntry
    {
        u32 format;
        u32 padding;
        uint64_t modifier;
    };
    static_assert(sizeof(DmabufFormatTableEntry) == 16);

    static Fd CreateFormatTable(std::span<const DmabufFormatTableEntry> entries)
    {
        Fd fd{ memfd_create("lilypad-dmabuf-format-table", MFD_CLOEXEC | MFD_ALLOW_SEALING) };
        if (!fd)
        {
            log_err(dmabuf, "memfd_create failed (errno: {})", errno);
            return {};
        }

        const u8 *data = reinterpret_cast<const u8 *>(entries.data());
        size_t remaining = entries.size_bytes();
        while (remaining > 0)
        {
            ssize_t written = write(fd, data, remaining);
            if (written < 0)
            {
                if (errno == EINTR)
                    continue;
                log_err(dmabuf, "Failed to write dmabuf format table (errno: {})", errno);
                return {};
            }
            data += written;
            remaining -= size_t(written);
        }

        fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE);
        return fd;
    }

    LinuxDmabufFeedbackV1::LinuxDmabufFeedbackV1(WaylandResourceDesc desc)
        : WaylandResource{ desc }
    {
        const Rc<IDrmModifierProvider> &device = GetDisplay()->GetDrmModifierProvider();

        std::vector<DmabufFormatTableEntry> entries;
        if (device)
        {
            for (const auto &[format, modifiers] : device->GetSupportedDrmModifiers())
            {
                for (uint64_t modifier : modifiers)
                    entries.emplace_back(DmabufFormatTableEntry{ .format = format, .modifier = modifier });
            }
        }

        if (entries.empty())
            return;

        Fd table = CreateFormatTable(entries);
        if (!table)
        {
            wl_client_post_no_memory(GetClient());
            return;
        }

        zwp_linux_dmabuf_feedback_v1_send_format_table(m_resource, table, u32(entries.size() * sizeof(DmabufFormatTableEntry)));

        dev_t mainDevice = GetDisplay()->GetDrmDevice();
        wl_array device_array;
        wl_array_init(&device_array);
        memcpy(wl_array_add(&device_array, sizeof(mainDevice)), &mainDevice, sizeof(mainDevice));

        wl_array indices;
        wl_array_init(&indices);
        for (size_t i = 0; i < entries.size(); i++)
            *reinterpret_cast<u16 *>(wl_array_add(&indices, sizeof(u16))) = u16(i);

        zwp_linux_dmabuf_feedback_v1_send_main_device(m_resource, &device_array);
        zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(m_resource, &device_array);
        zwp_linux_dmabuf_feedback_v1_send_tranche_formats(m_resource, &indices);
        zwp_linux_dmabuf_feedback_v1_send_tranche_flags(m_resource, 0);
        zwp_linux_dmabuf_feedback_v1_send_tranche_done(m_resource);
        zwp_linux_dmabuf_feedback_v1_send_done(m_resource);

        wl_array_release(&indices);
        wl_array_release(&device_array);
    }

    /////////////////
    // LinuxDmabufV1
    /////////////////

    LinuxDmabufV1::LinuxDmabufV1(WaylandResourceDesc desc)
        : WaylandResource{ desc }
    {
        if (m_version >= ZWP_LINUX_DMABUF_V1_GET_DEFAULT_FEEDBACK_SINCE_VERSION)
            return;

        const Rc<IDrmModifierProvider> &device = GetDisplay()->GetDrmModifierProvider();
        if (!device)
            return;

        for (const auto &[format, modifiers] : device->GetSupportedDrmModifiers())
        {
            std::vector<uint64_t> formatModifiers{ modifiers.begin(), modifiers.end() };
            SendModifiers(format, formatModifiers);
        }
    }

    void LinuxDmabufV1::wire_create_params(u32 params_id)
    {
        WaylandResource::Create<LinuxBufferParmsV1>(GetClient(), m_version, params_id);
    }

    void LinuxDmabufV1::wire_get_default_feedback(u32 id)
    {
        WaylandResource::Create<LinuxDmabufFeedbackV1>(GetClient(), m_version, id);
    }

    void LinuxDmabufV1::wire_get_surface_feedback(u32 id, wl_resource *surface)
    {
        WaylandResource::Create<LinuxDmabufFeedbackV1>(GetClient(), m_version, id);
    }

    void LinuxDmabufV1::SendModifiers(u32 format, std::span<const uint64_t> modifiers)
    {
        if (m_version < ZWP_LINUX_DMABUF_V1_MODIFIER_SINCE_VERSION)
        {
            if (Contains(modifiers, DRM_FORMAT_MOD_INVALID))
                zwp_linux_dmabuf_v1_send_format(m_resource, format);
            return;
        }

        if (modifiers.size() == 2 &&
            Contains(modifiers, DRM_FORMAT_MOD_INVALID) &&
            Contains(modifiers, DRM_FORMAT_MOD_LINEAR))
        {
            // If we have INVALID + LINEAR, then only send INVALID
            // to workaround an XWayland bug.
            constexpr uint64_t modifier = DRM_FORMAT_MOD_INVALID;
            zwp_linux_dmabuf_v1_send_modifier(m_resource, format,
                modifier >> 32, modifier & 0xFFFFFFFF);
            return;
        }

        for (uint64_t modifier : modifiers)
        {
            zwp_linux_dmabuf_v1_send_modifier(m_resource, format,
                modifier >> 32, modifier & 0xFFFFFFFF);
        }
    }
}
