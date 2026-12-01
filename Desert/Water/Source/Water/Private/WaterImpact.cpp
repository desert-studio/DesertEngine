#include <Water/Public/WaterImpact.hpp>

#include <algorithm>
#include <cmath>

namespace Desert::Water
{
    namespace
    {
        // What the queue ranks by: a fast entry and a fast slide disturb the surface most.
        [[nodiscard]] float StrengthOf( const WaterImpact& impact ) noexcept
        {
            return std::abs( impact.SpeedCmS ) + glm::length( impact.SlideXZ );
        }
    } // namespace

    void WaterImpactQueue::Push( const WaterImpact& impact )
    {
        if ( m_Pending.capacity() < kMaxPerFrame )
            m_Pending.reserve( kMaxPerFrame );
        if ( m_Pending.size() < kMaxPerFrame )
        {
            m_Pending.push_back( impact );
            return;
        }
        const auto weakest =
             std::min_element( m_Pending.begin(), m_Pending.end(), []( const WaterImpact& a, const WaterImpact& b )
                               { return StrengthOf( a ) < StrengthOf( b ); } );
        if ( StrengthOf( impact ) > StrengthOf( *weakest ) )
            *weakest = impact;
    }
} // namespace Desert::Water
