// DesertAsset {"Kind":"Shader","Guid":"b41f6f0ce27d49a5a8c3e9105d7764b2","Versions":{"SHDR":1},"Dependencies":[]}
Shader "WaterFoamUpdate"
{
    Fragment
    {
        // THE FOAM'S STEP (Water/WaterFoamField.glslh; System::WaterRenderer, "Water: Foam"): every texel of the
        // three windows takes the last frame's foam from upstream, lets it decay and adds what breaks on it now.
        // A texel the windows did not hold starts from the stationary state of its sources, never from nothing.
        #define DESERT_LINEAR_REPEAT_SAMPLER
        Uniform sampler LinearRepeatSampler;
        #include <Mesh/Surface/WaterRiver.glslh>

        In(0) vec2 v_TexCoord;
        Out(0) vec4 o_Foam;

        // The block and the rows: Water/Private/WaterLayout.hpp WaterFoamUBData, Water/Public/WaterLayout.hpp
        // WaterFoamBody / WaterFoamPlunge.
        #include <Generated/Water/WaterFoamUpdate.glslh>
        #include <Generated/Water/WaterFoamRows.glslh>
        Uniform(0) WaterFoamUB { DESERT_WaterFoamUniforms_MEMBERS };
        Uniform(1) texture2D FoamHistoryTexture;
        // This frame's interaction field ("Water: Interaction", Programs/Water/WaterInteractionUpdate.shader): RG16F,
        // R height (cm), G its rate (cm/s), in the SAME three windows as this target, so a texel reads its own pixel.
        Uniform(4) texture2D WaterInteractionTexture;

        layout( std430, binding = 2 ) readonly buffer WaterFoamBodies
        {
            WaterFoamBody FoamBodies[];
        };
        layout( std430, binding = 3 ) readonly buffer WaterFoamPlunges
        {
            WaterFoamPlunge FoamPlunges[];
        };

        #define WATER_FOAM_FETCH( t ) texelFetch( FoamHistoryTexture, t, 0 )
        #define WATER_FOAM_ORIGIN( l ) vec3( FoamPrevious[l].xy, WaterFoamOrigin[l].z )
        #define WATER_FOAM_SIDE WaterFoamShape.x
        #include <Water/WaterFoamField.glslh>

        // White water by speed: a river's own, from clear at 2 m/s to white at 5 m/s.
        float SpeedFoam( float speed )
        {
            return smoothstep( 200.0, 500.0, speed );
        }

        // The body whose water stands at a texel: the river the drawn bank clip gives it, else the highest still level
        // whose rectangle holds it (the shore field's own rule, WaterShoreField.cpp LevelAt); -1: none.
        int FoamBodyAt( vec2 world, int river )
        {
            int found = -1;
            for ( int b = 0; b < int( FoamTime.w + 0.5 ); ++b )
            {
                const WaterFoamBody body = FoamBodies[b];
                if ( int( body.Level.z + 0.5 ) != river + 1 )
                    continue;
                if ( river >= 0 )
                    return b; // its banks are its shape
                if ( any( lessThan( world, body.Footprint.xy ) ) || any( greaterThan( world, body.Footprint.zw ) ) )
                    continue;
                if ( found < 0 || body.Level.x > FoamBodies[found].Level.x )
                    found = b;
            }
            return found;
        }

        void main()
        {
            const ivec2 pixel = ivec2( gl_FragCoord.xy );
            const int   side  = int( WaterFoamShape.x + 0.5 );
            const int   level = min( pixel.x / side, 2 );
            const ivec2 slot  = ivec2( pixel.x - level * side, pixel.y );
            const ivec2 lower = ivec2( WaterFoamOrigin[level].xy );
            const ivec2 ij    = lower + ( ( slot - lower ) & ( side - 1 ) );
            const float texel = 1.0 / WaterFoamOrigin[level].z;
            const vec2  world = ( vec2( ij ) + 0.5 ) * texel;

            float     riverY;
            const int river = WaterRiverLevel( world, riverY ) ? WaterRiverOwner( world ) : -1;
            int       owner = river >= 0 ? FoamBodyAt( world, river ) : -1;
            const bool onRiver = owner >= 0;
            if ( !onRiver )
                owner = FoamBodyAt( world, -1 );
            if ( owner < 0 )
            {
                o_Foam = vec4( 0.0, 0.0, 0.0, 0.5 ); // no water stands here
                return;
            }
            const WaterFoamBody body = FoamBodies[owner];
            const vec3  flow    = onRiver ? WaterFlowAt( world ) : vec3( 0.0 );
            const float stillY  = onRiver ? riverY : body.Level.x;
            const int   set     = int( floor( body.Level.y + 0.5 ) );
            const float time    = FoamTime.x;
            const float dt      = FoamTime.y;
            const float slope   = body.Level.w;
            // The jacobian is taken at no coarser a step than 50 cm: a whitecap is a crest of a few metres, and a
            // far window's texel (up to several metres) filtered at its own size would smooth every crest away.
            const float jacobianStep = min( texel, 50.0 );
            const WaterSurface s = WaterSurfaceAt( set, world, stillY, time, time, jacobianStep, slope );
            const vec4  swell    = set >= 0 ? WaterWaveSets[set].Swell : vec4( 0.0 );

            // What breaks here now. A texel coarser than the step holds crests the one jacobian sample does not
            // resolve: the share of the texel that breaks is the step convolved with their spread, so the edge widens
            // by the unresolved part (0 at a 50 cm texel, towards one softness at a coarse one) on both sides.
            float cover = 0.0;
            if ( set >= 0 && s.Depth > 0.0 )
            {
                const float spread = body.Source.y * ( 1.0 - jacobianStep / texel );
                cover = body.Source.z * smoothstep( -spread, body.Source.y + spread, body.Source.x - s.Jacobian );
            }
            cover = max( cover, s.Front );
            cover = max( cover, SpeedFoam( length( flow.xy ) ) );
            if ( onRiver )
                cover = max( cover, 0.7 * WaterRiverBankBand( world, 1.0 ) * smoothstep( 30.0, 120.0, length( flow.xy ) ) );
            // The boils: white under every fall that lands here, as the water lands fast, thinning to its rim; their
            // outflow carries it away (below). Whichever body is under it - a river's pool or the ocean.
            const int plungeCount = int( FoamPlungeCount.x );
            vec2      plungeFlow  = vec2( 0.0 );
            for ( int k = 0; k < plungeCount; ++k )
            {
                const WaterFoamPlunge p = FoamPlunges[k];
                const float           d = distance( world, p.FootRadius.xz );
                if ( d >= p.FootRadius.w )
                    continue;
                cover = max( cover, SpeedFoam( p.Landing.z ) * ( 1.0 - d / p.FootRadius.w ) );
                plungeFlow += WaterPlungeAt( p.FootRadius, p.AcrossHalf, p.Landing, world );
            }
            // The rings and wakes the bodies leave: white only where they break. A ring is a glint, not foam; a wave
            // breaks at the Stokes limit of steepness (slope 0.443), its whitecap starts at half of it. The slope is
            // the field's height difference across one texel of this window (its neighbours in the same window).
            const int   lane   = level * side;
            const float rightH = texelFetch( WaterInteractionTexture, ivec2( lane + ( ( slot.x + 1 ) & ( side - 1 ) ), slot.y ), 0 ).r;
            const float leftH  = texelFetch( WaterInteractionTexture, ivec2( lane + ( ( slot.x - 1 ) & ( side - 1 ) ), slot.y ), 0 ).r;
            const float upH    = texelFetch( WaterInteractionTexture, ivec2( pixel.x, ( slot.y + 1 ) & ( side - 1 ) ), 0 ).r;
            const float downH  = texelFetch( WaterInteractionTexture, ivec2( pixel.x, ( slot.y - 1 ) & ( side - 1 ) ), 0 ).r;
            const float steep  = length( vec2( rightH - leftH, upH - downH ) ) / ( 2.0 * texel );
            const float kStokesSlope = 0.443;
            const float energy = smoothstep( 0.5 * kStokesSlope, kStokesSlope, steep );
            cover = max( cover, energy );
            cover = clamp( cover, 0.0, 1.0 );
            const float wetNow = set >= 0 && s.Depth + s.RunUp > 0.0 ? 1.0 : 0.0;

            // The stationary state: the surf's own lace inside the breaker line, the run-up's band of wet sand.
            const float surf = swell.y > 0.0 && slope > 0.0
                                    ? 0.45 * smoothstep( -0.3, 0.1, s.Depth / swell.y ) * ( 1.0 - smoothstep( 1.0, 2.0, s.Depth / swell.y ) )
                                    : 0.0;
            vec4 foam = vec4( max( cover, surf ), 0.6 * max( cover, surf ),
                              max( wetNow, swell.y > 0.0 && slope > 0.0 ? smoothstep( -1.0, -0.4, s.Depth / swell.y ) : 0.0 ), 0.5 );

            // The current that carries the foam: the wind's drift, the river, the breaking front's bore.
            const WaterShoreSample shore = WaterShoreAt( world );
            const vec2 bore     = s.Front * sqrt( GERSTNER_GRAVITY * max( s.Depth, 10.0 ) ) * shore.ShoreDirection;
            const vec2 velocity = ( onRiver ? flow.xy : body.Drift.xy ) + bore + plungeFlow;
            const vec2 from     = world - velocity * dt;
            const vec2 at       = from * WaterFoamOrigin[level].z - FoamPrevious[level].xy;
            const bool  moved = all( greaterThanEqual( world, FoamChanged.xy ) ) && all( lessThanEqual( world, FoamChanged.zw ) );
            if ( FoamTime.z > 0.5 && !moved && all( greaterThanEqual( at, vec2( 0.5 ) ) ) && all( lessThanEqual( at, vec2( float( side ) - 0.5 ) ) ) )
            {
                const vec4 held = WaterFoamLevel( level, from );
                foam.r = max( held.r * exp( -dt / body.Decay.x ), cover );
                foam.g = max( held.g * exp( -dt / body.Decay.y ), 0.8 * cover );
                // Wet sand dries where it is; nothing carries it.
                foam.b = max( WaterFoamLevel( level, world ).b * exp( -dt / body.Decay.z ), wetNow );
                foam.a = cover >= held.r ? 0.0 : min( held.a + dt / body.Decay.x, 1.0 );
            }
            // Eight bits stall a slow decay: a step is kept in the mean by one dithered count.
            const float noise = fract( 52.9829189 * fract( dot( gl_FragCoord.xy + 5.588238 * fract( time * 7.0 ) * 64.0, vec2( 0.06711056, 0.00583715 ) ) ) );
            o_Foam = clamp( foam + ( noise - 0.5 ) / 255.0, vec4( 0.0 ), vec4( 1.0 ) );
        }
    }

    Vertex
    {
        #include <Common/FullscreenTriangle.glslh>

        Out(0) vec2 v_TexCoord;

        void main()
        {
            v_TexCoord  = FullscreenTriangleUV();
            gl_Position = vec4(FullscreenTriangleNdc(), 0.0, 1.0);
        }
    }
}
