// DesertAsset {"Kind":"Shader","Guid":"3cbe4e29b1dd40699c59c2b47a8c3a23","Versions":{"SHDR":1},"Dependencies":[]}
Shader "WaterFlowInject"
{
    Compute
    {
        // THE FLOW'S SOURCES (WATER-SUPREME, Water/WaterFlowField.glslh; System::WaterRenderer "Water: Flow", the first
        // of its four passes): one group per source row, one lane per spawn stream. A sea edge releases the surf: the
        // discharge Q = depth * celerity * 2r of its strongest surge in pulses - the surf's period runs along the
        // shore, a surge pushes water up the beach, its crest is white; between surges the beach drains back
        // (WaterFlowAdvect frees what returns past the open sea). A river releases nothing (WATER-Z0-STABLE): its
        // discharge is its rest state (WaterFlowResolve adds the bake to every column), the particles carry only
        // what disturbs it; its outflow row is the sink WaterFlowAdvect frees the disturbance at.
        LocalSize(64, 1, 1);

        // Binding 24 WaterTiles (only its waves block, for the shore's frame) and binding 25 WaterShoreTexture.
        #include <Generated/Water/WaterMeshTiles.glslh>
        layout( std430, binding = 24 ) readonly buffer WaterTiles
        {
            DESERT_WaterWavesBlock_MEMBERS
            WaterTileRow WaterTileRows[];
        };

        #include <Water/WaterDepthField.glslh> // WaterShoreAt: no particle is released on land

        #define WATER_FLOW_FIELD_NO_BINDINGS
        #define WATER_FLOW_NO_SAMPLE
        #define WATER_FLOW_SOLVER
        #include <Generated/Water/WaterFlowField.glslh>
        Uniform(0) WaterFlowWindowUB { DESERT_WaterFlowWindow_MEMBERS };
        #include <Water/WaterFlowField.glslh>

        layout( std430, binding = 1 ) buffer WaterFlowParticles
        {
            WaterFlowParticle FlowParticles[];
        };
        layout( std430, binding = 2 ) buffer WaterFlowAlive
        {
            uint FlowAlive;
        };
        layout( std430, binding = 3 ) readonly buffer WaterFlowSources
        {
            WaterFlowSource FlowSources[];
        };

        // Particles one lane may release per step: the probe index m * kFlowProbes + p stays below
        // kFlowSpawnPerLane * kFlowProbes, so every (lane, probe) slot is distinct while
        // kFlowSpawnPerLane * kFlowProbes * sources * WATER_FLOW_GROUP <= MaxParticles (128 sources at 262144).
        // The C++ twins: Water::kFlowSpawnPerLane, kFlowSpawnProbes, kFlowSourceLanes; Water::FlowSourceCap caps the
        // sources dispatched by them.
        const uint kFlowSpawnPerLane = 4u;
        const uint kFlowProbes       = 8u;
        // WaterFlowSource::Flow.w, compared exactly (Water::kFlowSourceSeaEdge in WaterFlowField.hpp).
        const float kFlowSourceSeaEdge = 1.0;
        // The surf: one surge every kSurfPeriodS, its crest line running along the shore over kSurfAlongCm.
        const float kSurfPeriodS = 8.0;
        const float kSurfAlongCm = 6000.0;
        const float kTwoPi       = 6.28318531;

        bool ReleaseParticle( uint slotBase, uint laneGlobal, uint m, uint stride, WaterFlowParticle particle )
        {
            const uint maxParticles = FlowCounts.y;
            for ( uint p = 0u; p < kFlowProbes; ++p )
            {
                const uint slot = ( slotBase + laneGlobal + ( m * kFlowProbes + p ) * stride ) % maxParticles;
                if ( FlowParticles[slot].PositionVolume.w == 0.0 )
                {
                    FlowParticles[slot] = particle;
                    atomicAdd( FlowAlive, 1u );
                    return true;
                }
            }
            return false;
        }

        void main()
        {
            const uint sourceIndex = gl_WorkGroupID.x;
            if ( sourceIndex >= FlowCounts.w || FlowCounts.y == 0u )
                return;
            const WaterFlowSource source = FlowSources[sourceIndex];
            const uint  lane    = gl_LocalInvocationID.x;
            if ( source.Flow.w != kFlowSourceSeaEdge )
                return; // an outflow releases nothing (WaterFlowAdvect frees past it); no other kind exists
            const float dt      = FlowStep.y;
            const float texel0  = FlowLevel0.w;
            const float radius  = source.Place.w;
            const float depth   = source.Flow.y;
            const vec2  velocity = source.Flow.xz;
            const float speed   = length( velocity );
            if ( speed <= 0.0 || radius <= 0.0 || depth <= 0.0 || texel0 <= 0.0 )
                return;
            const vec2 along  = velocity / speed;
            const vec2 across = vec2( -along.y, along.x );
            const uint seed   = floatBitsToUint( FlowStep.x );

            // The particles this step owes: the strongest surge's (1.5 x) Q * dt over one particle's volume
            // (depth * texel0^2); each lane keeps its share by the surge.
            const float owed = 1.5 * speed * 2.0 * radius * dt / ( texel0 * texel0 );

            const uint stride     = FlowCounts.w * uint( WATER_FLOW_GROUP );
            const uint laneGlobal = sourceIndex * uint( WATER_FLOW_GROUP ) + lane;
            const uint slotBase   = FlowHash( seed );
            const uint owedWhole  = uint( owed );
            const float owedPart  = fract( owed );
            for ( uint m = 0u; m < kFlowSpawnPerLane; ++m )
            {
                const uint j = lane + m * uint( WATER_FLOW_GROUP );
                const uint h = FlowHash( seed ^ FlowHash( laneGlobal + m * stride ) );
                if ( j > owedWhole || ( j == owedWhole && FlowHash01( h ) >= owedPart ) )
                    break;
                const float u = FlowHash01( h ^ 0x9E3779B9u ) * 2.0 - 1.0;
                const float t = FlowHash01( h ^ 0x85EBCA6Bu );
                vec2 position = source.Place.xz + across * ( u * radius ) + along * ( t * speed * dt );
                // The surge at this point of the shore: a sharp crest, a long trough.
                const float phase = FlowStep.x / kSurfPeriodS - dot( position, across ) / kSurfAlongCm;
                const float pulse = pow( max( sin( kTwoPi * phase ), 0.0 ), 2.0 );
                const float surge = 0.3 + 1.2 * pulse;
                // A weaker surge releases fewer particles: the owed count scales with the speed.
                if ( FlowHash01( h ^ 0xC2B2AE35u ) >= surge / 1.5 )
                    continue;
                const vec2  v          = velocity * surge;
                const float turbulence = smoothstep( 0.7, 1.0, pulse );
                position += along * ( t * speed * dt * ( surge - 1.0 ) );
                // Never on land: the edge's span may cross the waterline.
                if ( WaterShoreAt( position ).GroundCm >= source.Place.y )
                    continue;
                WaterFlowParticle particle;
                particle.PositionVolume = vec4( position.x, source.Place.y, position.y, depth * texel0 * texel0 );
                particle.VelocityAge    = vec4( v, turbulence, 0.0 );
                ReleaseParticle( slotBase, laneGlobal, m, stride, particle );
            }
        }
    }
}
