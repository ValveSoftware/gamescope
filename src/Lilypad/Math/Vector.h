#pragma once

#include <Lilypad/Math/Basic.h>
#include <Lilypad/Math/Swizzle.h>

namespace lilypad
{
    // Align to 16 if the size is a multiple of 4 and T is 4 bytes in size.
    // to take advantage of aligned load/stores.
    template <typename T, size_t Size>
    struct VectorAlignmentHelper
    {
        // TODO: Re-enable if we aren't in a shared struct...
        static constexpr size_t Alignment = alignof( T );
        //static constexpr size_t Alignment =
        //    (Size % 4zu == 0 && sizeof(T) == 4zu)
        //        ? Max<size_t>(16zu, alignof(T))
        //        : alignof(T);
    };

    template <typename T, size_t Size>
    struct Vector : public Swizzle<T, VectorAlignmentHelper<T, Size>::Alignment, Size>
    {
        static constexpr size_t Alignment = VectorAlignmentHelper<T, Size>::Alignment;
        using DefaultLengthType = DefaultLengthTypeResolver<T>::LengthType;
        using DefaultLengthVec  = Vector<DefaultLengthType, Size>;

        using Swizzle<T, Alignment, Size>::Swizzle;

        constexpr       T& operator[](size_t index)       { return this->data[index]; }
        constexpr const T& operator[](size_t index) const { return this->data[index]; }


        constexpr const T* begin() const { return this->data.begin(); }
        constexpr       T* begin()       { return this->data.begin(); }
        constexpr const T* end()   const { return this->data.end();   }
        constexpr       T* end()         { return this->data.end();   }


        constexpr bool operator==(const Vector& other) const
        {
            return Equal(begin(), end(), other.begin());
        }

        constexpr bool operator!=(const Vector& other) const
        {
            return !operator==(other);
        }


        template <typename UnaryOperation>
        constexpr Vector TransformResult(UnaryOperation op) const
        {
            return Util::TransformResult<Vector>(begin(), end(), op);
        }

        template <typename BinaryOperation>
        constexpr Vector TransformResult(const T *other, BinaryOperation op) const
        {
            return Util::TransformResult<Vector>(begin(), end(), other, op);
        }

        template <typename BinaryOperation>
        constexpr Vector TransformResult(const Vector& other, BinaryOperation op) const
        {
            return TransformResult(other.begin(), op);
        }

        template <typename UnaryOperation>
        constexpr Vector& TransformInPlace(UnaryOperation op)
        {
            Util::Transform(begin(), end(), begin(), op);
            return *this;
        }

        template <typename BinaryOperation>
        constexpr Vector& TransformInPlace(const T *other, BinaryOperation op)
        {
            Util::Transform(begin(), end(), other, begin(), op);
            return *this;
        }

        template <typename BinaryOperation>
        constexpr Vector& TransformInPlace(const Vector& other, BinaryOperation op)
        {
            return TransformInPlace(other.begin(), op);
        }


        constexpr Vector operator-() const
        {
            return TransformResult(Math::Negate<T>);
        }


        constexpr Vector operator+(const Vector& other) const
        {
            return TransformResult(other, Math::Add<T>);
        }

        constexpr Vector operator-(const Vector& other) const
        {
            return TransformResult(other, Math::Subtract<T>);
        }

        constexpr Vector operator*(const Vector& other) const
        {
            return TransformResult(other, Math::Multiply<T>);
        }

        constexpr Vector operator*(const T& scalar) const
        {
            return TransformResult([scalar](T value) { return value * scalar; });
        }

        constexpr Vector operator/(const Vector& other) const
        {
            return TransformResult(other, Math::Divide<T>);
        }

        constexpr Vector operator/(const T& scalar) const
        {
            return TransformResult([scalar](T value) { return value / scalar; });
        }

        constexpr Vector operator%(const Vector& other) const
        {
            return TransformResult(other, Math::Modulo<T>);
        }

        constexpr Vector operator%(const T& scalar) const
        {
            return TransformResult([scalar](T value) { return value % scalar; });
        }


        constexpr Vector& operator+=(const Vector& other)
        {
            return TransformInPlace(other, Math::Add<T>);
        }

        constexpr Vector& operator-=(const Vector& other)
        {
            return TransformInPlace(other, Math::Subtract<T>);
        }

        constexpr Vector& operator*=(const Vector& other)
        {
            return TransformInPlace(other, Math::Multiply<T>);
        }

        constexpr Vector& operator*=(const T& scalar)
        {
            return TransformInPlace([scalar](T value) { return value * scalar; });
        }

        constexpr Vector& operator/=(const Vector& other)
        {
            return TransformInPlace(other, Math::Divide<T>);
        }

        constexpr Vector& operator/=(const T& scalar)
        {
            return TransformInPlace([scalar](T value) { return value / scalar; });
        }

        constexpr Vector& operator%=(const Vector& other)
        {
            return TransformInPlace(other, Math::Modulo<T>);
        }

        constexpr Vector& operator%=(const T& scalar)
        {
            return TransformInPlace([scalar](T value) { return value % scalar; });
        }

    };

    template <typename T, size_t Size>
    constexpr Vector<T, Size> operator*(T scalar, const Vector<T, Size>& Vector)
    {
        return Vector.TransformResult([scalar](T value) { return scalar * value; });
    }

    template <typename T, size_t Size>
    constexpr Vector<T, Size> operator/(T scalar, const Vector<T, Size>& Vector)
    {
        return Vector.TransformResult([scalar](T value) { return scalar / value; });
    }

    template <typename T, size_t Size>
    constexpr Vector<T, Size> operator%(T scalar, const Vector<T, Size>& Vector)
    {
        return Vector.TransformResult([scalar](T value) { return scalar % value; });
    }


    template <typename T, size_t Size>
    constexpr T accumulate(const Vector<T, Size>& a, T init = T{})
    {
        return Accumulate(a.begin(), a.end(), init);
    }

    template <typename T, size_t Size>
    constexpr T dot(const Vector<T, Size>& a, const Vector<T, Size>& b)
    {
        return accumulate(a * b);
    }

    template <typename T, size_t Size>
    constexpr T lengthSqr(const Vector<T, Size>& a)
    {
        return dot(a, a);
    }

    template <typename T, size_t Size, typename J = Vector<T, Size>::DefaultLengthType>
    constexpr J length(const Vector<T, Size>& a)
    {
        return sqrtf(J{ lengthSqr(a) });
    }

    template <typename T, size_t Size, typename J = Vector<T, Size>::DefaultLengthType>
    constexpr Vector<J, Size> normalize(const Vector<T, Size>& a)
    {
        return a * J{ rcp( length<T, Size>(a) ) };
    }

    template <typename T, size_t Size, typename J = Vector<T, Size>::DefaultLengthType>
    constexpr Vector<J, Size> rcp(const Vector<T, Size>& a)
    {
        return TransformResult<Vector<J, Size>>(a.begin(), a.end(), [](T value){ return rcp<T, J>(value); });
    }

    template <typename T, size_t Size>
    constexpr bool empty(const Vector<T, Size>& a)
    {
        return a == Vector<T, Size>::Zero;
    }

    template <typename T, size_t Size>
    constexpr bool identity(const Vector<T, Size>& a)
    {
        return a == Vector<T, Size>::Identity;
    }

    template <typename T, size_t Size>
    constexpr Vector<T, Size> Min(const Vector<T, Size>& a, const Vector<T, Size>& b)
    {
        return Util::TransformResult<Vector<T, Size>>(a.begin(), a.end(), b.begin(), [](T val_a, T val_b){ return Min(val_a, val_b); });
    }

    template <typename T, size_t Size>
    constexpr Vector<T, Size> Max(const Vector<T, Size>& a, const Vector<T, Size>& b)
    {
        return Util::TransformResult<Vector<T, Size>>(a.begin(), a.end(), b.begin(), [](T val_a, T val_b){ return Max(val_a, val_b); });
    }


    using float1 = Vector<float, 1>;
    using float2 = Vector<float, 2>;
    using float3 = Vector<float, 3>;
    using float4 = Vector<float, 4>;

    constexpr float1 operator""_float1(long double value)        { return float1{static_cast<float>(value)}; }
    constexpr float1 operator""_float1(unsigned long long value) { return float1{static_cast<float>(value)}; }

    constexpr float2 operator""_float2(long double value)        { return float2{static_cast<float>(value)}; }
    constexpr float2 operator""_float2(unsigned long long value) { return float2{static_cast<float>(value)}; }

    constexpr float3 operator""_float3(long double value)        { return float3{static_cast<float>(value)}; }
    constexpr float3 operator""_float3(unsigned long long value) { return float3{static_cast<float>(value)}; }

    constexpr float4 operator""_float4(long double value)        { return float4{static_cast<float>(value)}; }
    constexpr float4 operator""_float4(unsigned long long value) { return float4{static_cast<float>(value)}; }

    constexpr float cross(const float2& a, const float2& b)
    {
        return a.x * b.y - b.x * a.y;
    }

    constexpr float3 cross(const float3& a, const float3& b)
    {
        return
        {
            a[1] * b[2] - b[1] * a[2],
            a[2] * b[0] - b[2] * a[0],
            a[0] * b[1] - b[0] * a[1]
        };
    }

    using uint1 = Vector<u32, 1>;
    using uint2 = Vector<u32, 2>;
    using uint3 = Vector<u32, 3>;
    using uint4 = Vector<u32, 4>;

    constexpr uint1 operator""_uint1(long double value)        { return uint1{static_cast<uint>(value)}; }
    constexpr uint1 operator""_uint1(unsigned long long value) { return uint1{static_cast<uint>(value)}; }

    constexpr uint2 operator""_uint2(long double value)        { return uint2{static_cast<uint>(value)}; }
    constexpr uint2 operator""_uint2(unsigned long long value) { return uint2{static_cast<uint>(value)}; }

    constexpr uint3 operator""_uint3(long double value)        { return uint3{static_cast<uint>(value)}; }
    constexpr uint3 operator""_uint3(unsigned long long value) { return uint3{static_cast<uint>(value)}; }

    constexpr uint4 operator""_uint4(long double value)        { return uint4{static_cast<uint>(value)}; }
    constexpr uint4 operator""_uint4(unsigned long long value) { return uint4{static_cast<uint>(value)}; }


    using double1 = Vector<double, 1>;
    using double2 = Vector<double, 2>;
    using double3 = Vector<double, 3>;
    using double4 = Vector<double, 4>;

    constexpr double1 operator""_double1(long double value)        { return double1{static_cast<double>(value)}; }
    constexpr double1 operator""_double1(unsigned long long value) { return double1{static_cast<double>(value)}; }

    constexpr double2 operator""_double2(long double value)        { return double2{static_cast<double>(value)}; }
    constexpr double2 operator""_double2(unsigned long long value) { return double2{static_cast<double>(value)}; }

    constexpr double3 operator""_double3(long double value)        { return double3{static_cast<double>(value)}; }
    constexpr double3 operator""_double3(unsigned long long value) { return double3{static_cast<double>(value)}; }

    constexpr double4 operator""_double4(long double value)        { return double4{static_cast<double>(value)}; }
    constexpr double4 operator""_double4(unsigned long long value) { return double4{static_cast<double>(value)}; }


}
