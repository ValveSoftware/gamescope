#pragma once

namespace lilypad
{

    // A raw pointer class that's compatible with shared/unique_ptr + Rc semantics
    // eg. .get(), etc.
    // for compatibility with structures that use other types that assume ownership/lifetime
    // in some way.
    template <typename T>
    class RawPointer
    {
    public:
        RawPointer() { }
        RawPointer(std::nullptr_t) { }

        RawPointer(T* object)
            : m_ptr{ object }
        {
        }

        RawPointer(const RawPointer &other)
            : m_ptr{ other.m_ptr }
        {
        }

        RawPointer(RawPointer&& other)
            : m_ptr{ other.m_ptr }
        {
            other.m_ptr = nullptr;
        }

        ~RawPointer() { }

        RawPointer& operator = (std::nullptr_t)
        {
            m_ptr = nullptr;
            return *this;
        }

        RawPointer& operator = (const RawPointer& other)
        {
            m_ptr = other.m_ptr;
            return *this;
        }

        RawPointer& operator = (RawPointer&& other)
        {
            this->m_ptr = other.m_ptr;
            other.m_ptr = nullptr;
            return *this;
        }

        T& operator *  () const { return *m_ptr; }
        T* operator -> () const { return  m_ptr; }
        T* get() const { return m_ptr; }

        bool operator == (const RawPointer& other) const { return m_ptr == other.m_ptr; }
        bool operator != (const RawPointer& other) const { return m_ptr != other.m_ptr; }

        bool operator == (T *other) const { return m_ptr == other; }
        bool operator != (T *other) const { return m_ptr == other; }

        bool operator == (std::nullptr_t) const { return m_ptr == nullptr; }
        bool operator != (std::nullptr_t) const { return m_ptr != nullptr; }

        operator bool() const { return m_ptr != nullptr; }
        operator T*() const { return m_ptr; }
    private:
        T* m_ptr = nullptr;
    };

}
