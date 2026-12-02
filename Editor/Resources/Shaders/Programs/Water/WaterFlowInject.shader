// DesertAsset {"Kind":"Shader","Guid":"3cbe4e29b1dd40699c59c2b47a8c3a23","Versions":{"SHDR":1},"Dependencies":[]}
Shader "WaterFlowInject"
{
    Compute
    {
        // THE FLOW'S SOURCES (WATER-SUPREME, Water/WaterFlowField.glslh; System::WaterRenderer "Water: Flow", the first
        // of its four passes): one group per source row, one lane per spawn stream. A river inflow keeps its discharge
        // Q = depth * speed * 2r: every step it releases the particles that carry Q * dt, each the column of the held
        // depth over one finest texel, spread across the inflow and along one step of its travel. A sea edge does the
        // same in pulses: the surf's period runs along the shore, a surge pushes water up the beach, its crest is
        // white; between surges the beach drains back (WaterFlowAdvect frees what returns past the open sea). A river
        // seed (WATER-RIVER-CHANNEL) is the initial condition, not a discharge: its block's columns are filled up to the
        // river's surface from the depth the atlas holds, so a block already full receives nothing.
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
        #define WATER_FLOW_SOLVER
        #include <Generated/Water/WaterFlowField.glslh>
        Uniform(0) WaterFlowWindowUB { DESERT_WaterFlowWindow_MEMBERS };
        #extension GL_EXT_samplerless_texture_functions : require
        // What a seed block already holds: in a seeding step the host splats and resolves the current particles in
        // this step's window before Inject (WaterFoamSimulation.cpp "Water: Flow Resolve Held").
        layout( set = 0, binding = 7 ) uniform texture2DArray WaterFlowTexture;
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
        // WaterFlowSource::Flow.w, compared exactly (Water::kFlowSource* in WaterFlowField.hpp).
        const float kFlowSourceRiverInflow = 0.0;
        const float kFlowSourceSeaEdge     = 1.0;
        const float kFlowSourceRiverSeed   = 2.0;
        // A seed block's side in columns (Water::kFlowSeedBlockTexels): kFlowSeedBlockTexels^2 columns =
        // WATER_FLOW_GROUP lanes x kFlowSpawnPerLane releases, one column each.
        const uint kFlowSeedBlockTexels = 16u;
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

        // A river seed (kFlowSourceRiverSeed): lane and release m own column k = lane + m * WATER_FLOW_GROUP of the
        // block; each column short of the river's surface by kFlowDryCm or more gets one particle of its deficit.
        void SeedBlock( const WaterFlowSource source, uint sourceIndex, uint lane )
        {
            const float halfSide = source.Place.w; // half the block's side, cm
            if ( halfSide <= 0.0 )
                return;
            const float spacing    = 2.0 * halfSide / float( kFlowSeedBlockTexels );
            const uint  seed       = floatBitsToUint( FlowStep.x );
            const uint  stride     = FlowCounts.w * uint( WATER_FLOW_GROUP );
            const uint  laneGlobal = sourceIndex * uint( WATER_FLOW_GROUP ) + lane;
            const uint  slotBase   = FlowHash( seed );
            for ( uint m = 0u; m < kFlowSpawnPerLane; ++m )
            {
                const uint k        = lane + m * uint( WATER_FLOW_GROUP );
                const vec2 cell     = vec2( float( k % kFlowSeedBlockTexels ), float( k / kFlowSeedBlockTexels ) );
                const vec2 position = source.Place.xz + ( ( cell + 0.5 ) / float( kFlowSeedBlockTexels / 2u ) - 1.0 ) * halfSide;
                const float target  = source.Place.y - WaterShoreAt( position ).GroundCm;
                if ( target <= 0.0 )
                    continue; // land
                float       simulated;
                const float held = FlowAtlasBlended( position, simulated ).x;
                if ( simulated <= 0.0 )
                    continue; // outside every window: no level would hold the column
                const float deficit = target - max( held, 0.0 );
                if ( deficit < kFlowDryCm )
                    continue; // full: the row may be dispatched again without overfilling
                WaterFlowParticle particle;
                particle.PositionVolume = vec4( position.x, source.Place.y, position.y, deficit * spacing * spacing );
                particle.VelocityAge    = vec4( source.Flow.xz, 0.0, 0.0 );
                ReleaseParticle( slotBase, laneGlobal, m, stride, particle );
            }
        }

        void main()
        {
            const uint sourceIndex = gl_WorkGroupID.x;
            if ( sourceIndex >= FlowCounts.w || FlowCounts.y == 0u )
                return;
            const WaterFlowSource source = FlowSources[sourceIndex];
            const uint  lane    = gl_LocalInvocationID.x;
            const float kind    = source.Flow.w;
            if ( kind == kFlowSourceRiverSeed )
            {
                SeedBlock( source, sourceIndex, lane );
                return;
            }
            if ( kind != kFlowSourceRiverInflow && kind != kFlowSourceSeaEdge )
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

            // The particles this step owes: Q * dt over one particle's volume (depth * texel0^2).
            float owed = speed * 2.0 * radius * dt / ( texel0 * texel0 );
            const bool sea = kind == kFlowSourceSeaEdge;
            // A sea edge owes the discharge of its strongest surge (1.5 x); each lane keeps its share by the surge.
            if ( sea )
                owed *= 1.5;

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
                vec2 v        = velocity;
                float turbulence = 0.0;
                if ( sea )
                {
                    // The surge at this point of the shore: a sharp crest, a long trough.
                    const float phase = FlowStep.x / kSurfPeriodS - dot( position, across ) / kSurfAlongCm;
                    const float pulse = pow( max( sin( kTwoPi * phase ), 0.0 ), 2.0 );
                    const float surge = 0.3 + 1.2 * pulse;
                    // A weaker surge releases fewer particles: the owed count scales with the speed.
                    if ( FlowHash01( h ^ 0xC2B2AE35u ) >= surge / 1.5 )
                        continue;
                    v          = velocity * surge;
                    turbulence = smoothstep( 0.7, 1.0, pulse );
                    position  += along * ( t * speed * dt * ( surge - 1.0 ) );
                }
                // Never on land: the inflow's disc may cross the bank.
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
