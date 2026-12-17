#pragma once

#include <cstddef>

namespace lilypad
{

    template <typename T, void(* Deleter)(T *)>
    class DeletePtr
    {
    public:
        DeletePtr() { }
        DeletePtr(std::nullptr_t) { }

        DeletePtr(T* ptr)
            : m_ptr{ ptr }
        {
        }

        DeletePtr(const DeletePtr& other) = delete;

        DeletePtr(DeletePtr&& other)
            : m_ptr{ other.m_ptr }
        {
            other.m_ptr = nullptr;
        }

        ~DeletePtr()
        {
            if (m_ptr)
                Deleter(m_ptr);
        }

        DeletePtr& operator = (std::nullptr_t)
        {
            if (m_ptr)
                Deleter(m_ptr);
            m_ptr = nullptr;
            return *this;
        }

        DeletePtr& operator = (const DeletePtr& other) = delete;

        DeletePtr& operator = (DeletePtr&& other)
        {
            if (this != &other)
            {
                if (m_ptr)
                    Deleter(m_ptr);
                this->m_ptr = other.m_ptr;
                other.m_ptr = nullptr;
            }
            return *this;
        }

        T& operator *  () const { return *m_ptr; }
        T* operator -> () const { return  m_ptr; }
        T* get() const { return m_ptr; }

        bool operator == (const DeletePtr& other) const { return m_ptr == other.m_ptr; }
        bool operator != (const DeletePtr& other) const { return m_ptr != other.m_ptr; }

        bool operator == (T *pOther) const { return m_ptr == pOther; }
        bool operator != (T *pOther) const { return m_ptr != pOther; }

        bool operator == (std::nullptr_t) const { return m_ptr == nullptr; }
        bool operator != (std::nullptr_t) const { return m_ptr != nullptr; }

        operator bool() const { return m_ptr != nullptr; }
        operator T*() const { return m_ptr; }
    private:
        T* m_ptr = nullptr;
    };

}
