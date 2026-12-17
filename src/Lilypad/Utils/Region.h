#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <pixman.h>
#include <span>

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
            i64 maxWidth = i64(INT32_MAX) - i64(x);
            i64 maxHeight = i64(INT32_MAX) - i64(y);
            u32 clampedWidth = maxWidth <= 0 ? 0u : static_cast<u32>(std::min<u64>(width, static_cast<u64>(maxWidth)));
            u32 clampedHeight = maxHeight <= 0 ? 0u : static_cast<u32>(std::min<u64>(height, static_cast<u64>(maxHeight)));
            pixman_region32_init_rect(&m_region, x, y, clampedWidth, clampedHeight);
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
            if (this != &other)
            {
                pixman_region32_fini(&m_region);
                m_region = other.m_region;
                pixman_region32_init(&other.m_region);
            }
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

        bool ContainsPoint(i32 x, i32 y) const
        {
            return pixman_region32_contains_point(&m_region, x, y, nullptr);
        }

        bool IsEmpty() const
        {
            return !pixman_region32_not_empty(&m_region);
        }

        void Clear()
        {
            pixman_region32_clear(&m_region);
        }

        bool operator==(const Region &other) const
        {
            return pixman_region32_equal(&m_region, &other.m_region);
        }

        const pixman_region32_t *Raw() const { return &m_region; }
        pixman_region32_t *Raw() { return &m_region; }

        Box GetExtents() const
        {
            return *pixman_region32_extents( &m_region );
        }

        std::span<const Box> GetRectangles() const
        {
            int count = 0;
            const Box *rects = pixman_region32_rectangles( &m_region, &count );
            return count > 0
                ? std::span<const Box>{ rects, static_cast<size_t>( count ) }
                : std::span<const Box>{};
        }

        bool Confine( double x1, double y1, double x2, double y2, double &outX, double &outY ) const
        {
            auto isFinite = []( double v )
            {
                return ( std::bit_cast<uint64_t>( v ) & 0x7ff0000000000000ull ) != 0x7ff0000000000000ull;
            };
            if ( !isFinite( x1 ) || !isFinite( y1 ) || !isFinite( x2 ) || !isFinite( y2 ) )
                return false;

            Box box{};
            if ( !pixman_region32_contains_point( &m_region, static_cast<int>( std::floor( x1 ) ), static_cast<int>( std::floor( y1 ) ), &box ) )
                return false;

            ConfineInternal( x1, y1, x2, y2, outX, outY, box );
            return true;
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
        // Adapted from:
        // https://gitlab.freedesktop.org/wlroots/wlroots/-/blob/master/util/region.c
        // License available in their repo and in our LICENSE file.
        void ConfineInternal( double x1, double y1, double x2, double y2, double &outX, double &outY, Box box ) const
        {
            double xClamped = std::fmax( std::fmin( x2, box.x2 - 1 ), box.x1 );
            double yClamped = std::fmax( std::fmin( y2, box.y2 - 1 ), box.y1 );

            if ( std::floor( xClamped ) == std::floor( x2 ) && std::floor( yClamped ) == std::floor( y2 ) )
            {
                outX = x2;
                outY = y2;
                return;
            }

            double dx = x2 - x1;
            double dy = y2 - y1;
            double delta = 1.0;
            if ( dx != 0.0 )
                delta = std::fmin( delta, std::fabs( xClamped - x1 ) / std::fabs( dx ) );
            if ( dy != 0.0 )
                delta = std::fmin( delta, std::fabs( yClamped - y1 ) / std::fabs( dy ) );

            double x = std::fmax( std::fmin( delta * dx + x1, box.x2 - 1 ), box.x1 );
            double y = std::fmax( std::fmin( delta * dy + y1, box.y2 - 1 ), box.y1 );

            int xExt = static_cast<int>( std::floor( x ) ) + ( dx == 0 ? 0 : dx > 0 ? 1 : -1 );
            int yExt = static_cast<int>( std::floor( y ) ) + ( dy == 0 ? 0 : dy > 0 ? 1 : -1 );

            if ( pixman_region32_contains_point( &m_region, xExt, yExt, &box ) )
            {
                ConfineInternal( x, y, x2, y2, outX, outY, box );
            }
            else if ( dx == 0 || dy == 0 )
            {
                outX = x;
                outY = y;
            }
            else
            {
                bool borderingX = x == box.x1 || x == box.x2 - 1;
                bool borderingY = y == box.y1 || y == box.y2 - 1;

                if ( borderingX == borderingY )
                {
                    double x2Potential = x;
                    double y2Potential = y;
                    double tmp1 = 0.0;
                    double tmp2 = 0.0;
                    ConfineInternal( x, y, x, y2, tmp1, y2Potential, box );
                    ConfineInternal( x, y, x2, y, x2Potential, tmp2, box );
                    if ( std::fabs( x2Potential - x ) > std::fabs( y2Potential - y ) )
                    {
                        outX = x2Potential;
                        outY = y;
                    }
                    else
                    {
                        outX = x;
                        outY = y2Potential;
                    }
                }
                else if ( borderingX )
                {
                    ConfineInternal( x, y, x, y2, outX, outY, box );
                }
                else if ( borderingY )
                {
                    ConfineInternal( x, y, x2, y, outX, outY, box );
                }
            }
        }

        pixman_region32_t m_region;
    };

    inline const Region Region::Max{ INT32_MIN, INT32_MIN, UINT32_MAX, UINT32_MAX };

}
