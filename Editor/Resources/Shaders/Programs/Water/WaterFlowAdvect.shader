// DesertAsset {"Kind":"Shader","Guid":"a258f56173174a72ac3f9ec64917de93","Versions":{"SHDR":1},"Dependencies":[]}
Shader "WaterFlowAdvect"
{
    Compute
    {
        // THE FLOW'S STEP (WATER-SUPREME, Water/WaterFlowField.glslh; "Water: Flow", last pass): every live particle
        // is one column of the shallow water equations. It takes a share of the resolved flow's velocity (the grid's
        // PIC part: the particles do not drift apart), is pushed down the water surface's slope (-g grad bed - grad P / h,
        // a wall where the neighbour is a dry bank above it), loses speed to the bed's roughness (Manning), slides
        // around every obstacle (free slip against the obstacle's own motion; the blow is whitewater), climbs a bank only
        // as high as its speed carries it, and keeps the whitewater it met. It is freed when it leaves every window,
        // passes a river's outflow, returns to the open sea, or lies stranded on a dry bed.
        LocalSize(64, 1, 1);

        // Binding 24 WaterTiles (only its waves block, for the shore's frame) and binding 25 WaterShoreTexture: the bed.
        #include <Generated/Water/WaterMeshTiles.glslh>
        layout( std430, binding = 24 ) readonly buffer WaterTiles
        {
            DESERT_WaterWavesBlock_MEMBERS
            WaterTileRow WaterTileRows[];
        };

        #define WATER_FLOW_FIELD_NO_BINDINGS
        #define WATER_FLOW_SOLVER
        #include <Generated/Water/WaterFlowField.glslh>
        Uniform(0) WaterFlowWindowUB { DESERT_WaterFlowWindow_MEMBERS };
        #extension GL_EXT_samplerless_texture_functions : require
        layout( set = 0, binding = 7 ) uniform texture2DArray WaterFlowTexture; // this step's atlas (Resolve)
        #include <Water/WaterFlowField.glslh>

        layout( std430, binding = 1 ) buffer WaterFlowParticles
        {
            WaterFlowParticle FlowParticles[];
        };
        layout( std430, binding = 2 ) buffer WaterFlowAlive
        {
            uint FlowAlive;
        };
        // The frame's source rows (FlowCounts.w, the cap's first): only the outflows are read here.
        layout( std430, binding = 3 ) readonly buffer WaterFlowSources
        {
            WaterFlowSource FlowSources[];
        };
        // WaterFlowSource::Flow.w of an outflow, compared exactly (Water::kFlowSourceRiverOutflow).
        const float kFlowSourceRiverOutflow = 3.0;

        layout( std430, binding = 6 ) readonly buffer WaterFlowObstacles
        {
            WaterFlowObstacleRow FlowObstacles[];
        };

        const float kPicShare          = 0.1;    // the grid's share of a particle's velocity per step
        const float kMaxSlope          = 1.0;    // |acceleration| <= g * this: a cliff is a fall, not a cannon
        const float kManningN          = 0.03;   // s / m^(1/3): a natural stream bed
        const float kTurbulenceDecayS  = 2.0;    // whitewater fades over this e-folding time
        const float kOpenSeaCm         = 4000.0; // past this shore distance a particle has returned to the sea
        const float kStrandedAgeS      = 2.0;    // a particle older than this on a dry bed has soaked in
        const float kImpactFullCmS     = 200.0;  // an obstacle blow this fast is full whitewater
        const float kBankRestitution   = 0.5;    // what a particle keeps of its speed into a bank it cannot climb

        void Free( uint index )
        {
            FlowParticles[index].PositionVolume = vec4( 0.0 );
            FlowParticles[index].VelocityAge    = vec4( 0.0 );
            atomicAdd( FlowAlive, 0xFFFFFFFFu );
        }
        // Past a river's outflow: downstream of its line (at most two half widths on) and within its half width plus
        // one texel across. The sink twin of the inflow: what crosses the line leaves the flow.
        bool PastOutflow( vec2 worldXZ )
        {
            for ( uint s = 0u; s < FlowCounts.w; ++s )
            {
                const WaterFlowSource source = FlowSources[s];
                const float           speed  = length( source.Flow.xz );
                if ( source.Flow.w != kFlowSourceRiverOutflow || speed <= 0.0 || source.Place.w <= 0.0 )
                    continue;
                const vec2  along  = source.Flow.xz / speed;
                const vec2  d      = worldXZ - source.Place.xz;
                const float down   = dot( d, along );
                const float across = abs( dot( d, vec2( -along.y, along.x ) ) );
                if ( down > 0.0 && down <= 2.0 * source.Place.w && across <= source.Place.w + FlowTexelAt( worldXZ ) )
                    return true;
            }
            return false;
        }

        // A neighbour column as the slope sees it: (bed, depth); a dry bank above our surface is a wall - our own column.
        vec2 SlopeColumn( vec2 worldXZ, vec2 own, float ownSurface )
        {
            const WaterFlow s   = WaterFlowSample( worldXZ );
            const float     bed = s.SurfaceY - s.DepthCm;
            return ( s.DepthCm <= 0.0 && bed > ownSurface ) ? own : vec2( bed, s.DepthCm );
        }

        void main()
        {
            const uint index = gl_GlobalInvocationID.x;
            if ( index >= FlowCounts.y )
                return;
            WaterFlowParticle particle = FlowParticles[index];
            if ( particle.PositionVolume.w <= 0.0 )
                return;
            const float dt      = FlowStep.y;
            const float gravity = FlowStep.z;
            vec2  position   = particle.PositionVolume.xz;
            vec2  velocity   = particle.VelocityAge.xy;
            float turbulence = particle.VelocityAge.z;
            float age        = particle.VelocityAge.w + dt;

            const WaterFlow here = WaterFlowSample( position );
            if ( here.Simulated <= 0.0 || WaterShoreAt( position ).ShoreDistanceCm > kOpenSeaCm
                 || ( here.DepthCm <= 0.0 && age > kStrandedAgeS ) || PastOutflow( position ) )
            {
                Free( index );
                return;
            }
            const float bed     = here.SurfaceY - here.DepthCm;
            const float depth   = max( here.DepthCm, 1.0 );
            const float surface = bed + here.DepthCm;
            if ( here.DepthCm > 0.0 )
                velocity = mix( velocity, here.VelocityCmS, kPicShare );

            // The slope of the water surface by central differences at the finest level's texel.
            const float e   = FlowTexelAt( position );
            const vec2  own = vec2( bed, here.DepthCm );
            const vec2  xp  = SlopeColumn( position + vec2( e, 0.0 ), own, surface );
            const vec2  xm  = SlopeColumn( position - vec2( e, 0.0 ), own, surface );
            const vec2  zp  = SlopeColumn( position + vec2( 0.0, e ), own, surface );
            const vec2  zm  = SlopeColumn( position - vec2( 0.0, e ), own, surface );
            const vec2  gradBed = vec2( xp.x - xm.x, zp.x - zm.x ) / ( 2.0 * e );
            const vec2  gradPressure = vec2( WaterFlowPressure( xp.y, gravity ) - WaterFlowPressure( xm.y, gravity ),
                                             WaterFlowPressure( zp.y, gravity ) - WaterFlowPressure( zm.y, gravity ) )
                                     / ( 2.0 * e );
            vec2        acceleration = -gravity * gradBed - gradPressure / depth;
            const float accelerationLength = length( acceleration );
            if ( accelerationLength > gravity * kMaxSlope )
                acceleration *= gravity * kMaxSlope / accelerationLength;
            velocity += acceleration * dt;

            // Manning's bed friction, implicit (stable on a film): dv/dt = -g n^2 |v| v / h^(4/3), in metres.
            const float speedM    = length( velocity ) * 0.01;
            const float frictionS = 9.81 * kManningN * kManningN * speedM / pow( depth * 0.01, 4.0 / 3.0 );
            velocity /= 1.0 + dt * frictionS;

            vec2 next = position + velocity * dt;

            // Obstacles: out through the nearer side face, free slip relative to the obstacle's motion.
            for ( uint o = 0u; o < FlowCounts.z; ++o )
            {
                const WaterFlowObstacleRow row = FlowObstacles[o];
                vec2  normalXZ;
                float inside;
                if ( !FlowObstacleHit( row.Centre.xyz, row.HalfExtent.xyz, row.Rotation, vec3( next.x, surface, next.y ),
                                       normalXZ, inside ) )
                    continue;
                next += normalXZ * ( inside + 0.5 );
                vec2        relative = velocity - row.Velocity.xz;
                const float into     = dot( relative, normalXZ );
                if ( into < 0.0 )
                {
                    relative -= normalXZ * into;
                    turbulence = max( turbulence, clamp( -into / kImpactFullCmS, 0.0, 1.0 ) );
                }
                velocity = row.Velocity.xz + relative;
            }

            // A bank: the water climbs it only as high as its speed lifts it (v^2 / 2g); above that it stays and turns.
            float nextBed = WaterShoreAt( next ).GroundCm;
            if ( nextBed > surface + dot( velocity, velocity ) / ( 2.0 * gravity ) )
            {
                next    = position;
                nextBed = bed;
                const float slope = length( gradBed );
                const vec2  up    = slope > 1.0e-4 ? gradBed / slope : -normalize( velocity + vec2( 1.0e-6 ) );
                const float climb = dot( velocity, up );
                if ( climb > 0.0 )
                    velocity -= ( 1.0 + kBankRestitution ) * climb * up;
            }

            turbulence = max( turbulence, here.Turbulence ) * exp( -dt / kTurbulenceDecayS );

            particle.PositionVolume = vec4( next.x, nextBed + here.DepthCm, next.y, particle.PositionVolume.w );
            particle.VelocityAge    = vec4( velocity, clamp( turbulence, 0.0, 1.0 ), age );
            FlowParticles[index]    = particle;
        }
    }
}
