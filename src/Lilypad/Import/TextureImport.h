#pragma once

#include <Lilypad/DRM/DmabufAttributes.h>
#include <Lilypad/Utils/Rc.h>
#include <Lilypad/Utils/ShmPool.h>

#include <variant>

namespace lilypad
{

    struct ShmTextureAttributes
    {
        std::shared_ptr<ShmPool> pool;

        u32 offset = 0;
        u32 width = 0;
        u32 height = 0;
        u32 stride = 0;
        u32 format = 0;

        ShmAccess Access() const
        {
            return ShmAccess{ pool, offset };
        }
    };

    class TextureImport final : public IRcObject
    {
    public:
        template <typename T>
        TextureImport( IRcObject *parent, T attributes )
            : m_parent{ parent }
            , m_attributes{ std::move( attributes ) }
        {
        }

        u32 AddRef() override
        {
            return m_parent->AddRef();
        }
        u32 Release() override
        {
            return m_parent->Release();
        }

        template <typename T>
        bool Is() const
        {
            return std::holds_alternative<T>( m_attributes );
        }

        template <typename T>
        T &Get()
        {
            return std::get<T>( m_attributes );
        }

        template <typename T>
        const T &Get() const
        {
            return std::get<T>( m_attributes );
        }

        bool IsShm() const { return Is<ShmTextureAttributes>(); }
        bool IsDmabuf() const { return Is<DmabufAttributes>(); }

        u32 GetWidth() const
        {
            return std::visit( []( const auto &attrs ) { return static_cast<u32>( attrs.width ); }, m_attributes );
        }

        u32 GetHeight() const
        {
            return std::visit( []( const auto &attrs ) { return static_cast<u32>( attrs.height ); }, m_attributes );
        }

    private:
        IRcObject *m_parent;
        std::variant<ShmTextureAttributes, DmabufAttributes> m_attributes;
    };

}
