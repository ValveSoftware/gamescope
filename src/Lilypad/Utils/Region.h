#pragma once

#include <span>
#include <cstdint>
#include <pixman.h>

namespace lilypad
{
    using Box = pixman_box32_t;

    class Region
    {
    public:
        Region()
        {
            pixman_region32_init(&m_region);
        }

        Region(const Region& other)
        {
            pixman_region32_init(&m_region);
            pixman_region32_copy(&m_region, &other.m_region);
        }

        Region(Region&& other)
            : m_region{ other.m_region }
        {
            pixman_region32_init(&other.m_region);
        }

        Region(i32 x, i32 y, u32 width, u32 height)
        {
            pixman_region32_init_rect(&m_region, x, y, width, height);
        }

        Region(std::span<Box> boxes)
        {
            pixman_region32_init_rects(&m_region, boxes.data(), static_cast<int>(boxes.size()));
        }

        ~Region()
        {
            pixman_region32_fini(&m_region);
        }

        Region& operator = (const Region &other)
        {
            pixman_region32_copy(&m_region, &other.m_region);
            return *this;
        }

        Region& operator = (Region &&other)
        {
            m_region = other.m_region;
            pixman_region32_init(&other.m_region);
            return *this;
        }

        void Translate(i32 x, i32 y)
        {
            pixman_region32_translate(&m_region, x, y);
        }

        void Intersect(const Region &other)
        {
            pixman_region32_intersect(&m_region, &m_region, &other.m_region);
        }
        void Union(const Region &other)
        {
            pixman_region32_union(&m_region, &m_region, &other.m_region);
        }
        void Subtract(const Region &other)
        {
            pixman_region32_subtract(&m_region, &m_region, &other.m_region);
        }

        bool ContainsPoint(i32 x, i32 y)
        {
            return pixman_region32_contains_point(&m_region, x, y, nullptr);
        }

        static Region Intersect(const Region &a, const Region &b)
        {
            Region newRegion;
            pixman_region32_intersect(&newRegion.m_region, &a.m_region, &b.m_region);
            return newRegion;
        }
        static Region Union(const Region &a, const Region &b)
        {
            Region newRegion;
            pixman_region32_union(&newRegion.m_region, &a.m_region, &b.m_region);
            return newRegion;
        }
        static Region Subtract(const Region &a, const Region &b)
        {
            Region newRegion;
            pixman_region32_subtract(&newRegion.m_region, &a.m_region, &b.m_region);
            return newRegion;
        }

        static const Region Max;

    private:
        pixman_region32_t m_region;
    };

    inline const Region Region::Max{ INT32_MIN, INT32_MIN, UINT32_MAX, UINT32_MAX };

}
