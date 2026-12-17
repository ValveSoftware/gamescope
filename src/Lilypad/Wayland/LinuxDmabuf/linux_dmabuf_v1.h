#pragma once

#include <Lilypad/DRM/Include.h>
#include <Lilypad/DRM/DmabufAttributes.h>
#include <Lilypad/Utils/Fd.h>
#include <Lilypad/Wayland/Utils/WaylandProtocol.h>
#include <Lilypad/Wayland/Utils/WaylandDisplay.h>
#include <Lilypad/Wayland/Core/wl_buffer.h>
#include <Lilypad/Utils/Algorithm.h>

#include <array>
#include <optional>

#include <linux-dmabuf-v1-protocol.h>

namespace lilypad
{

    class LinuxBufferParmsV1 : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( zwp_linux_buffer_params_v1, 4 );
        WL_PROTO_DEFAULT_CONSTRUCTOR();

        void wire_add(i32 fd, u32 plane_idx, u32 offset, u32 stride, u32 modifier_hi, u32 modifier_lo);
        void wire_create(i32 width, i32 height, u32 format, u32 flags);
        void wire_create_immed(u32 buffer_id, i32 width, i32 height, u32 format, u32 flags);
    private:
        bool Validate(i32 width, i32 height, u32 format, u32 flags, bool allowFailed = false, bool *outFailed = nullptr) const;
        WlBuffer *CreateBuffer(u32 buffer_id, i32 width, i32 height, u32 format);

        DmabufAttributes m_attributes{};
        bool m_used = false;
    };

    inline const struct zwp_linux_buffer_params_v1_interface LinuxBufferParmsV1::Implementation =
    {
        WL_PROTO_DESTROY(destroy),
        WL_PROTO_WIRE(LinuxBufferParmsV1, add),
        WL_PROTO_WIRE(LinuxBufferParmsV1, create),
        WL_PROTO_WIRE(LinuxBufferParmsV1, create_immed),
    };


    class LinuxDmabufFeedbackV1 : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( zwp_linux_dmabuf_feedback_v1, 4 );
        LinuxDmabufFeedbackV1(WaylandResourceDesc desc);
    };

    inline const struct zwp_linux_dmabuf_feedback_v1_interface LinuxDmabufFeedbackV1::Implementation =
    {
        WL_PROTO_DESTROY(destroy),
    };


    class LinuxDmabufV1 : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( zwp_linux_dmabuf_v1, 4 );
        LinuxDmabufV1(WaylandResourceDesc desc);

        void wire_create_params(u32 params_id);
        void wire_get_default_feedback(u32 id);
        void wire_get_surface_feedback(u32 id, wl_resource *surface);

        void SendModifiers(u32 format, std::span<const uint64_t> modifiers);
    };

    inline const struct zwp_linux_dmabuf_v1_interface LinuxDmabufV1::Implementation =
    {
        WL_PROTO_DESTROY(destroy),
        WL_PROTO_WIRE(LinuxDmabufV1, create_params),
        WL_PROTO_WIRE(LinuxDmabufV1, get_default_feedback),
        WL_PROTO_WIRE(LinuxDmabufV1, get_surface_feedback),
    };

}
