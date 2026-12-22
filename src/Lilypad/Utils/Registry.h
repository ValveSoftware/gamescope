#pragma once

#include <mutex>
#include <shared_mutex>
#include <vector>

#include <Lilypad/Utils/Rc.h>

namespace lilypad
{

    inline size_t s_NextGlobalObjectTypeIndex = 0;

    class Registry
    {
    public:
        Registry()
        {
            m_objects.reserve(32);
        }

        template <typename T>
        void Register( T* pObject )
        {
            std::unique_lock lock{ m_mutex };
            GetObjectSet<T>().emplace_back( pObject );
        }

        template <typename T>
        void Unregister( T* pObject )
        {
            std::unique_lock lock{ m_mutex };
            std::erase( GetObjectSet<T>(), pObject );
        }

        template <typename T>
        std::vector<Rc<T>> GetObjects() const
        {
            std::vector<Rc<T>> objects;

            {
                std::shared_lock lock{ m_mutex };
                const size_t idx = GetObjectTypeIndex<T>();
                if (idx >= m_objects.size())
                    return {};

                // reserve?
                for (IRcObject *object : m_objects[idx])
                {
                    objects.push_back(static_cast<T *>(object));
                }
            }
            return objects;
        }

    private:
        template <typename T>
        std::vector<IRcObject *> &GetObjectSet()
        {
            const size_t idx = GetObjectTypeIndex<T>();
            if (idx >= m_objects.size())
                m_objects.resize(idx + 1);

            return m_objects[idx];
        }

        template <typename T>
        size_t GetObjectTypeIndex() const
        {
            static const size_t idx = s_NextGlobalObjectTypeIndex++;
            return idx;
        }
    private:
        mutable std::shared_mutex m_mutex;
        std::vector<std::vector<IRcObject *>> m_objects;
    };

}
