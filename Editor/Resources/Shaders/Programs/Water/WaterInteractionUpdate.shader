// DesertAsset {"Kind":"Shader","Guid":"2cc3852b7cc8417bab57c6f348c5ccc2","Versions":{"SHDR":1},"Dependencies":[]}
Shader "WaterInteractionUpdate"
{
    Fragment
    {
        // THE INTERACTION FIELD'S STEP (Water/WaterInteractionField.glslh; System::WaterRenderer, "Water: Interaction",
        // recorded before "Water: Foam", which reads this frame's field as its sixth source): the rings, crowns and
        // wakes the bodies leave on the still plane, RG16F (R height cm, G its rate cm/s), in the foam's three windows.
        // Every texel takes the last frame's field from upstream (the liquid carries it), steps the linear wave
        // equation, takes this frame's impacts as its sources (rings on each body's waterline, a wake on its bow),
        // loses its energy to the liquid's viscosity and holds nothing under ice.
        In(0) vec2 v_TexCoord;
        Out(0) vec4 o_Field;
        // The history and the shore field are texture2Ds with no sampler, read with textureSize/texelFetch.
        #extension GL_EXT_samplerless_texture_functions : require

        // The frame's windows: WaterWavesBlock's WaterFoamOrigin / WaterFoamShape, the foam's own (the buffer is the
        // block Mesh/Surface/WaterMeshTiles.glslh declares; that header is not included: it brings the wave textures,
        // which this pass does not bind).
        #include <Generated/Water/WaterMeshTiles.glslh>
        layout( std430, binding = 24 ) readonly buffer WaterTiles
        {
            DESERT_WaterWavesBlock_MEMBERS
            WaterTileRow WaterTileRows[];
        };
        // The one shore field (WaterShoreTexture, placed by the block's WaterShoreFrame / WaterShoreShape), read as
        // "Water: Foam" reads it: its shore distance drives the shore's extra ice (ShoreBiasCm).
        #include <Water/WaterDepthField.glslh>

        // The block and the rows: Water/Private/WaterLayout.hpp WaterInteractionUBData, Water/Public/WaterLayout.hpp
        // WaterFoamBody / WaterFoamImpact.
        #include <Generated/Water/WaterInteractionUpdate.glslh>
        #include <Generated/Water/WaterFoamRows.glslh>
        Uniform(0) WaterInteractionUB { DESERT_WaterInteractionUniforms_MEMBERS };
        Uniform(1) texture2D WaterInteractionHistory;

        layout( std430, binding = 2 ) readonly buffer WaterFoamBodies
        {
            WaterFoamBody FoamBodies[];
        };
        layout( std430, binding = 3 ) readonly buffer WaterFoamImpacts
        {
            WaterFoamImpact Impacts[];
        };
        #include <Water/WaterInteractionContract.glslh>
        layout( std430, binding = 4 ) readonly buffer WaterIceRowsBuffer
        {
            WaterIceRow WaterIceRows[];
        };

        // The ice and the liquid of a body through the one rule (WaterIceSample, WaterViscousDecayOf); the history's
        // windows stand where the foam's history stands (Previous = FoamPrevious).
        #define WATER_FOAM_FETCH( t ) texelFetch( WaterInteractionHistory, t, 0 )
        #define WATER_FOAM_ORIGIN( l ) vec3( Previous[l].xy, WaterFoamOrigin[l].z )
        #define WATER_FOAM_SIDE WaterFoamShape.x
        #define WATER_INTERACTION_FIELD_NO_BINDINGS
        #include <Water/WaterInteractionField.glslh>

        // The bounds a step may reach: RG16F holds them exactly enough, and a texel driven past them is not a wave
        // any more but a hole in the surface.
        const float kMaxHeightCm = 100.0;
        const float kMaxRateCmS  = 1000.0;
        const float kGravityCmS2 = 981.0;

        // The body whose water stands at a texel: the highest still level whose rectangle holds it (the foam's
        // FoamBodyAt without the river's bank clip: the river texture is not bound here, and a ring needs only the
        // liquid and the ice under it); -1: none.
        int InteractionBodyAt( vec2 world )
        {
            int found = -1;
            for ( int b = 0; b < FoamBodies.length(); ++b )
            {
                const WaterFoamBody body = FoamBodies[b];
                if ( any( lessThan( world, body.Footprint.xy ) ) || any( greaterThan( world, body.Footprint.zw ) ) )
                    continue;
                if ( found < 0 || body.Level.x > FoamBodies[found].Level.x )
                    found = b;
            }
            return found;
        }

        // The last frame's field at grid texel @p ij of @p level (R height, G rate); a texel the history's window did
        // not hold, or a frame with no history, is still water: zero.
        vec2 HistoryAt( int level, ivec2 ij, int side )
        {
            const ivec2 lower = ivec2( Previous[level].xy );
            if ( Time.z < 0.5 || any( lessThan( ij, lower ) ) || any( greaterThanEqual( ij, lower + side ) ) )
                return vec2( 0.0 );
            return WATER_FOAM_FETCH( ( ij & ( side - 1 ) ) + ivec2( level * side, 0 ) ).rg;
        }

        // The last frame's field at the continuous grid position @p at of @p level (texel centres at whole numbers):
        // Catmull-Rom over the 4x4 texels around it, exact at a whole position. Not bilinear: a ring of 8.8 texels
        // carried at 150 cm/s loses 4 % of itself per bilinear step (0.007 of it after 2 s), the wake with it.
        vec2 HistoryCatmullRomAt( int level, vec2 at, int side )
        {
            const vec2  base = floor( at );
            const vec2  f    = at - base;
            const vec2  w0   = f * ( -0.5 + f * ( 1.0 - 0.5 * f ) );
            const vec2  w1   = 1.0 + f * f * ( -2.5 + 1.5 * f );
            const vec2  w2   = f * ( 0.5 + f * ( 2.0 - 1.5 * f ) );
            const vec2  w3   = f * f * ( -0.5 + 0.5 * f );
            const vec4  wx   = vec4( w0.x, w1.x, w2.x, w3.x );
            const vec4  wy   = vec4( w0.y, w1.y, w2.y, w3.y );
            const ivec2 ij0  = ivec2( base ) - 1;
            vec2        sum  = vec2( 0.0 );
            for ( int y = 0; y < 4; ++y )
            {
                vec2 row = vec2( 0.0 );
                for ( int x = 0; x < 4; ++x )
                    row += wx[x] * HistoryAt( level, ij0 + ivec2( x, y ), side );
                sum += wy[y] * row;
            }
            return sum;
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

            const int owner = InteractionBodyAt( world );
            if ( owner < 0 )
            {
                o_Field = vec4( 0.0 ); // no water stands here
                return;
            }
            // The owner's row of WaterIceRows: the frame body index the foam row carries (WaterFoamBody.Source.w).
            const int body = int( FoamBodies[owner].Source.w + 0.5 );
            const float dt = Time.y;

            // One pass over the frame's impacts gathers both what carries the field here and what it is struck with.
            // The carry: the liquid's own velocity (FlowPad.xy) at the impacts of THIS texel's body, blended by inverse
            // square distance (Shepard; the radius keeps a texel under a body finite); a body with no impact this frame
            // carries it at its wind drift, as the foam is carried. The sources: every impact near this texel,
            // whichever body it hit (an impact is local; its body index is for its row and for the carry).
            const int impactCount = int( Time.w + 0.5 );
            vec2      flowSum     = vec2( 0.0 );
            float     flowWeight  = 0.0;
            vec2      source      = vec2( 0.0 ); // added to (height, rate) after the step
            for ( int k = 0; k < impactCount; ++k )
            {
                const WaterFoamImpact impact = Impacts[k];
                const float           radius = max( impact.PositionRadius.z, 0.5 * texel );
                const float           d      = distance( world, impact.PositionRadius.xy );
                if ( int( impact.PositionRadius.w + 0.5 ) == body )
                {
                    const float weight = 1.0 / ( d * d + radius * radius );
                    flowSum += weight * impact.FlowPad.xy;
                    flowWeight += weight;
                }
                // Every source is a ring on the body's waterline: a stamp w = 2 texels wide (the narrowest the grid
                // resolves) at ringR = radius from the centre, (1 - 2v^2) exp(-v^2), v = (d - ringR) / w. Its
                // d-weighted volume is zero (the first moment is odd in v), so the field's mean never drifts into a
                // standing hump; its wavelength is the stamp's (~4.4 w), not the body's, so a 2 s pulse leaves as
                // three rings and more. A ring under two stamp widths would fold over the centre: ringR >= 2 w.
                const float w     = 2.0 * texel;
                const float ringR = max( radius, 2.0 * w );
                if ( abs( d - ringR ) > 3.0 * w )
                    continue;
                const float v        = ( d - ringR ) / w;
                const float ring     = ( 1.0 - 2.0 * v * v ) * exp( -v * v );
                const float speed    = impact.SpeedSlide.x;
                const bool  crossing = impact.SpeedSlide.y != 0.0; // its submerged share changed: it crosses the surface
                // The entry and every heave after it: the crest takes the volume the waterline section displaces this
                // frame (pi radius^2 speed dt, up going in, down coming out); the crest lobe |v| < 1/sqrt(2) holds
                // 2 pi ringR w sqrt(2) e^-0.5 of the stamp's amplitude. A bobbing body so radiates a ring per bob.
                if ( crossing )
                    source.r += speed * dt * ring * ( radius * radius ) / ( 2.0 * 0.8578 * ringR * w );
                // The crown (D9): an entry faster than Wave.y throws the water at the waterline up at the excess
                // speed, spread over the frames the body takes to cross its own size (speed * dt / radius of it).
                if ( crossing && speed > Wave.y )
                    source.g += ( speed - Wave.y ) * min( speed * dt / radius, 1.0 ) * ring;
                // The wake: a body sliding through the liquid (SpeedSlide.zw, relative to it) piles the water on its
                // bow arc, max( 0, n . slide ), at its stagnation head slide^2 / 2g, raised at the rate the body sweeps
                // the stamp ((slide / w)^2 of the head per second, times this frame's dt). A body held in a current
                // and a towed body give the same wake.
                const vec2  slide      = impact.SpeedSlide.zw;
                const float slideSpeed = length( slide );
                if ( slideSpeed > 0.0 && d > 0.0 )
                {
                    const float bow  = max( 0.0, dot( ( world - impact.PositionRadius.xy ) / d, slide / slideSpeed ) );
                    const float head = slideSpeed * slideSpeed / ( 2.0 * kGravityCmS2 );
                    const float rate = slideSpeed / w;
                    source.g += head * rate * rate * dt * bow * ring;
                }
            }
            const vec2 flow  = flowWeight > 0.0 ? flowSum / flowWeight : FoamBodies[owner].Drift.xy;
            const vec2 shift = flow * dt / texel; // texels the liquid moved this frame

            // The field is carried with the liquid (semi-Lagrangian, from upstream, Catmull-Rom; still water reads its
            // own texel), then steps the wave equation, explicit and stable: the ring speed held under half a texel
            // per step at this window's texel (Wave.x is the finest window's, already under it there). The laplacian
            // stays on the unshifted stencil: its error is O(shift), a fifth of a texel at 150 cm/s.
            const vec2  here  = HistoryAt( level, ij, side );
            vec2        field = any( notEqual( shift, vec2( 0.0 ) ) ) ? HistoryCatmullRomAt( level, vec2( ij ) - shift, side ) : here;
            const float c     = dt > 0.0 ? min( Wave.x, 0.5 * texel / dt ) : Wave.x;
            const float laplacian = ( HistoryAt( level, ij + ivec2( 1, 0 ), side ).r + HistoryAt( level, ij - ivec2( 1, 0 ), side ).r +
                                      HistoryAt( level, ij + ivec2( 0, 1 ), side ).r + HistoryAt( level, ij - ivec2( 0, 1 ), side ).r -
                                      4.0 * here.r ) / ( texel * texel );
            field.g += c * c * laplacian * dt + source.g;
            field.r += source.r;
            field.r += field.g * dt;

            // The liquid's viscosity takes the shortest wave the window holds (k = pi / texel) at its rate; honey
            // stills a ring in a second, water hardly at all.
            field *= exp( -WaterViscousDecayOf( body, 3.14159265 / texel ) * dt );
            // Ice holds the surface: nothing moves under it, the shore's extra ice (ShoreBiasCm) included.
            if ( WaterIceSample( body, world, WaterShoreAt( world ).ShoreDistanceCm ).Mask > 0.5 )
                field = vec2( 0.0 );
            o_Field = vec4( clamp( field.r, -kMaxHeightCm, kMaxHeightCm ), clamp( field.g, -kMaxRateCmS, kMaxRateCmS ), 0.0, 0.0 );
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
