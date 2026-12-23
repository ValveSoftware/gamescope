#pragma once

#include <algorithm>
#include <vector>

namespace lilypad
{

    template <typename TObserver>
    class ObserverList
    {
    public:
        void Add( TObserver *observer )
        {
            if ( observer && !std::ranges::contains( m_observers, observer ) )
                m_observers.push_back( observer );
        }

        void Remove( TObserver *observer )
        {
            std::erase( m_observers, observer );
        }

        void Clear()
        {
            m_observers.clear();
        }

        bool IsEmpty() const
        {
            return m_observers.empty();
        }

        template <typename Fn>
        void Notify( Fn &&fn ) const
        {
            auto snapshot = m_observers;
            for ( TObserver *observer : snapshot )
            {
                if ( std::ranges::contains( m_observers, observer ) )
                    fn( *observer );
            }
        }

        template <typename Pred, typename Fn>
        void NotifyWhile( Pred &&pred, Fn &&fn ) const
        {
            auto snapshot = m_observers;
            for ( TObserver *observer : snapshot )
            {
                if ( !pred() )
                    return;
                if ( std::ranges::contains( m_observers, observer ) )
                    fn( *observer );
            }
        }

    private:
        std::vector<TObserver *> m_observers;
    };

}
