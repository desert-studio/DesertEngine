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
        // WaterFoamBody.
        #include <Generated/Water/WaterFoamUpdate.glslh>
        #include <Generated/Water/WaterFoamRows.glslh>
        Uniform(0) WaterFoamUB { DESERT_WaterFoamUniforms_MEMBERS };
        Uniform(1) texture2D FoamHistoryTexture;
        // This frame's interaction field ("Water: Interaction", Programs/Water/WaterInteractionUpdate.shader): RG16F,
        // R height (cm), G its rate (cm/s), in this frame's three windows (WaterFoamOrigin).
        Uniform(4) texture2D WaterInteractionTexture;

        layout( std430, binding = 2 ) readonly buffer WaterFoamBodies
        {
            WaterFoamBody FoamBodies[];
        };

        #define WATER_FOAM_FETCH( t ) texelFetch( FoamHistoryTexture, t, 0 )
        #define WATER_FOAM_ORIGIN( l ) vec3( FoamPrevious[l].xy, WaterFoamOrigin[l].z )
        #define WATER_FOAM_SIDE WaterFoamShape.x
        #include <Water/WaterFoamField.glslh>
        // The field read as the surface reads it (Water/WaterInteractionField.glslh: one choice of window by the
        // point). This program binds no ice rows: the ice is absent here. Its windows are the ones stated above - the
        // history's - see FieldInHistoryWindows.
        #define WATER_INTERACTION_FIELD_NO_BINDINGS
        #define WATER_INTERACTION_FIELD_NO_ICE
        #define WATER_INTERACTION_FETCH( t ) texelFetch( WaterInteractionTexture, t, 0 )
        #include <Water/WaterInteractionField.glslh>

        // White water by speed: a river's own, from clear at 2 m/s to white at 5 m/s (the baked flow outside the
        // flow windows, which knows no turbulence).
        float SpeedFoam( float speed )
        {
            return smoothstep( 200.0, 500.0, speed );
        }

        // WHITE WATER FROM THE FLOW (WATER-SUPREME): the solver's turbulence (the jet torn on a ledge, the boil where
        // a fall lands, the wake behind a rock) and the hydraulic jump - a shooting column (Froude above 1, the C++
        // twin Water::FlowFroude) next to a subcritical one breaks white where the flow drops back. 0 outside every
        // window: the caller keeps its baked sources. The solver's own numbers (WaterFlowWindowBuffer, set 1
        // WATER_FLOW_WINDOW_BINDING): its gravity (FlowStep.z) and its finest texel (FlowLevel0.w).
        float FlowFroude( vec2 velocityCmS, float depthCm )
        {
            return length( velocityCmS ) / sqrt( FlowStep.z * max( depthCm, 1.0e-3 ) );
        }
        // The windows' blend bands are seams of the solve, not of the water: a level fades into the coarser one (or
        // into the body's bake) there, so a depth or speed step across the band is the two answers meeting. No jump
        // is read from a point in them; the solver's own turbulence still counts.
        bool FlowBlendBand( vec2 world )
        {
            const float w0 = FlowLevelWeight( 0, world );
            return FlowLevelWeight( 1, world ) < 1.0 || ( w0 > 0.0 && w0 < 1.0 );
        }
        float FlowFoam( vec2 world, float texel )
        {
            const WaterFlow here = WaterFlowSample( world );
            if ( !( here.Simulated > 0.5 ) || WaterFlowWet( here ) < WATER_RIVER_BANK_CLIP )
                return 0.0;
            // The jump: the column upstream (one texel of this foam window or of the solve, the coarser) shoots, this
            // one no longer does.
            const vec2      dir  = length( here.VelocityCmS ) > 1.0 ? normalize( here.VelocityCmS ) : vec2( 0.0 );
            const vec2      upXZ = world - dir * max( texel, FlowLevel0.w );
            const WaterFlow up   = WaterFlowSample( upXZ );
            const float     jump = up.Simulated > 0.5 && !FlowBlendBand( world ) && !FlowBlendBand( upXZ )
                                       ? smoothstep( 1.0, 2.0, FlowFroude( up.VelocityCmS, up.DepthCm ) ) *
                                              ( 1.0 - smoothstep( 0.6, 1.0, FlowFroude( here.VelocityCmS, here.DepthCm ) ) )
                                       : 0.0;
            return clamp( max( here.Turbulence, jump ), 0.0, 1.0 );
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

        // Whether the field, written in this frame's windows, reads true through the history's windows stated above
        // (WATER_FOAM_ORIGIN: Water/WaterFoamField.glslh expands it once, for the history). The two differ by the
        // windows' scroll since the history, d texels. A window's share (WaterFoamWindowWeight) is 0 within 2 % of
        // its side from its edge; the field's taps (WaterInteractionLevel) reach 2.5 texels from the point. So with
        // d <= 0.02 Side - 3 every tap of a window with a share lies in both windows, its slot holds this frame's
        // texel of the same grid point, and the two readings differ only in how the shares fade across the 2-10 %
        // edge band - one band-limited field in both windows. A jump past that (a teleport) reads no field for the
        // frame. The 0.02 is WaterFoamWindowWeight's own edge; a weight of (window, side, point) would remove it.
        bool FieldInHistoryWindows()
        {
            float shift = 0.0;
            for ( int l = 0; l < 3; ++l )
            {
                const vec2 d = abs( FoamPrevious[l].xy - WaterFoamOrigin[l].xy );
                shift        = max( shift, max( d.x, d.y ) );
            }
            return shift <= 0.02 * WaterFoamShape.x - 3.0;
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
            // The current: the flow's inside a window (WaterFlowAt), whichever body stands here - the river's pool,
            // the surf on the beach, the outflow from a fall's foot; the river's bake outside it.
            const vec3  flowHere = WaterFlowAt( world );
            const vec3  flow     = onRiver || flowHere.z > 0.0 ? flowHere : vec3( 0.0 );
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

            // What breaks here now: one water, one share of foam in every window. The jacobian is the same 50 cm one
            // in every window, and a coarse texel's sample of it is a point of the same water as a fine texel's, so
            // the same edge - from the threshold Source.x over one softness Source.y - is its share too. A coarse
            // window that widened the edge painted where J lies above the threshold, where no fine texel of the same
            // water breaks: far strokes over a near sea without foam.
            float cover = 0.0;
            if ( set >= 0 && s.Depth > 0.0 )
                cover = body.Source.z * smoothstep( 0.0, body.Source.y, body.Source.x - s.Jacobian );
            cover = max( cover, s.Front );
            const WaterFlow simulated = WaterFlowSample( world );
            if ( simulated.Simulated > 0.5 )
                cover = max( cover, FlowFoam( world, texel ) );
            else
                cover = max( cover, SpeedFoam( length( flow.xy ) ) );
            if ( onRiver )
                cover = max( cover, 0.7 * WaterRiverBankBand( world, 1.0 ) * smoothstep( 30.0, 120.0, length( flow.xy ) ) );
            // The bodies' white water: only the bow of a wake, where the field's surface is thrown faster than a
            // crown (FoamCrown.x, the crown's entry speed, cm/s). An entry paints none: its crown is the liquid's
            // EntrySplash VFX, and its rings rise slower than the crown (WaterInteractionUpdate.shader holds them
            // under it) - a running ring is a broken glint, never foam. The field is read at this texel's world point
            // through the one choice of window the surface uses, filtered, never by this atlas pixel.
            if ( FieldInHistoryWindows() )
            {
                vec2        fieldSlope;
                const float rate = WaterInteractionAt( world, fieldSlope ).y;
                cover = max( cover, smoothstep( FoamCrown.x, 2.0 * FoamCrown.x, abs( rate ) ) );
            }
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
            const vec2 velocity = ( flow.z > 0.0 ? flow.xy : body.Drift.xy ) + bore;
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
