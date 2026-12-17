#pragma once

#include <Lilypad/Utils/NonCopyable.h>

#include <cstdint>
#include <atomic>

namespace lilypad
{

    class IRcObject : public NonCopyable
    {
    public:
        virtual ~IRcObject() = default;

        virtual u32 AddRef() = 0;
        virtual u32 Release() = 0;
    };

    #define RC_FORWARD( type ) \
        u32 AddRef() override { return type::AddRef(); } \
        u32 Release() override { return type::Release(); }

    class RcObjectOverridable : public IRcObject
    {
    public:
        u32 AddRef() override
        {
            u32 refCount = m_refCountPublic++;
            if (!refCount)
                AddRefPrivate();
            return refCount;
        }

        u32 Release() override
        {
            u32 refCount = --m_refCountPublic;
            if (!refCount)
                ReleasePrivate();
            return refCount;
        }

        u32 AddRefPrivate()
        {
            return m_refCountPrivate++;
        }

        u32 ReleasePrivate()
        {
            u32 refCountPrivate = --m_refCountPrivate;
            if (!refCountPrivate)
            {
                m_refCountPrivate += 0x80000000;
                delete this;
            }

            return refCountPrivate;
        }

        u32 GetRefCount() const
        {
            return m_refCountPublic;
        }

        u32 GetRefCountPrivate() const
        {
            return m_refCountPrivate;
        }

        bool HasLivePublicReferences() const
        {
            return bool(m_refCountPublic.load());
        }

        bool HasLivePrivateReferences() const
        {
            return bool(m_refCountPrivate.load() & 0x7FFFFFFF);
        }

        bool HasLiveReferences() const
        {
            return HasLivePublicReferences() || HasLivePrivateReferences();
        }

    private:
        std::atomic<u32> m_refCountPublic{ 0u };
        std::atomic<u32> m_refCountPrivate{ 0u };
    };

    class RcObject : public RcObjectOverridable
    {
    public:
        u32 AddRef() final
        {
            return RcObjectOverridable::AddRef();
        }

        u32 Release() override
        {
            return RcObjectOverridable::Release();
        }
    };

    template <typename T, bool Public>
    struct RcRef_
    {
        static void AddRef(T *object) { object->AddRef(); }
        static void Release(T *object) { object->Release(); }
    };

    template <typename T>
    struct RcRef_<T, false>
    {
        static void AddRef(T *object) { object->AddRefPrivate(); }
        static void Release(T *object) { object->ReleasePrivate(); }
    };

    template <typename T, bool Public = true>
    class Rc
    {
        template <typename Tx, bool Publicx>
        friend class Rc;

        using RcRef = RcRef_<T, Public>;
    public:
        using element_type = T;

        Rc() { }
        Rc(std::nullptr_t) { }

        Rc(T *object)
            : m_object{ object }
        {
            this->AddRef();
        }

        Rc(const Rc &other)
            : m_object{ other.m_object }
        {
            this->AddRef();
        }

        template <typename Tx, bool Publicx>
        Rc(const Rc<Tx, Publicx>& other)
            : m_object{ other.m_object }
        {
            this->AddRef();
        }

        Rc(Rc&& other)
            : m_object{ other.m_object }
        {
            other.m_object = nullptr;
        }

        template <typename Tx>
        Rc(Rc<Tx, Public>&& other)
            : m_object{ other.m_object }
        {
            other.m_object = nullptr;
        }

        Rc &operator = (std::nullptr_t)
        {
            this->Release();
            m_object = nullptr;
            return *this;
        }

        Rc &operator = (const Rc &other)
        {
            other.AddRef();
            this->Release();
            m_object = other.m_object;
            return *this;
        }

        template <typename Tx>
        Rc &operator = (const Rc<Tx, Public>& other)
        {
            other.AddRef();
            this->Release();
            m_object = other.m_object;
            return *this;
        }

        Rc &operator = (Rc&& other)
        {
            this->Release();
            this->m_object = other.m_object;
            other.m_object = nullptr;
            return *this;
        }

        template <typename Tx>
        Rc &operator = (Rc<Tx, Public>&& other)
        {
            this->Release();
            this->m_object = other.m_object;
            other.m_object = nullptr;
            return *this;
        }

        ~Rc()
        {
            this->Release();
        }

        T**       operator & ()       { return &m_object; }
        T* const* operator & () const { return &m_object; }

        T& operator *  () const { return *m_object; }
        T *operator -> () const { return  m_object; }
        T *get() const { return m_object; }

        bool operator == (const Rc &other) const { return m_object == other.m_object; }
        bool operator != (const Rc &other) const { return m_object != other.m_object; }

        bool operator == (T *pOther) const { return m_object == pOther; }
        bool operator != (T *pOther) const { return m_object != pOther; }

        bool operator == (std::nullptr_t) const { return m_object == nullptr; }
        bool operator != (std::nullptr_t) const { return m_object != nullptr; }

        operator bool() const { return m_object != nullptr; }

    private:
        T *m_object = nullptr;

        inline void AddRef() const
        {
            if (m_object != nullptr)
                RcRef::AddRef(m_object);
        }

        inline void Release() const
        {
            if (m_object != nullptr)
                RcRef::Release(m_object);
        }
    };

    template <typename T>
    using PrivateRc = Rc<T, false>;

}

// Custom specialization of std::hash can be injected in namespace std.
template <typename T>
struct std::hash<lilypad::Rc<T>>
{
    std::size_t operator()(const lilypad::Rc<T>& x) const noexcept
    {
        return std::hash<T *>{}( x.get() );
    }
};
