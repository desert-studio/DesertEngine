// DesertAsset {"Kind":"Shader","Guid":"2cc3852b7cc8417bab57c6f348c5ccc2","Versions":{"SHDR":1},"Dependencies":[]}
Shader "WaterInteractionUpdate"
{
    Fragment
    {
        // THE INTERACTION FIELD'S STEP (Water/WaterInteractionField.glslh; System::WaterRenderer, "Water: Interaction",
        // recorded before "Water: Foam", which reads this frame's field as its sixth source): the rings and wakes
        // the bodies leave on the still plane, RG16F (R height cm, G its rate cm/s), in the foam's three windows.
        // Every texel takes the last frame's field from upstream (the liquid carries it), steps the linear wave
        // equation, takes this frame's impacts as its sources (impulses into the rate: rings on each body's waterline,
        // a wake on its bow), lets its rings leave through the window's and the body's edges, loses its energy to the
        // liquid's viscosity and to the gravity branch's own decay, and holds nothing under ice.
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
        // A ring's height at most this share of its body's radius over one whole crossing of the surface (a 100 cm
        // crate: ~9 cm), however much water the waterline section displaces: most of an entry's volume leaves as the
        // splash and the flow under the body, not as the ring.
        const float kRingShareOfRadius = 0.15;
        // A rate impulse g0 into the stamp raises pulses g0 w / (kImpulseToRise c) high: 2 sqrt(2) e^0.5, the
        // inverse of half the peak of the stamp's antiderivative v exp(-v^2) (dimensionless).
        const float kImpulseToRise = 4.6634;
        // The decay time of the field's gravity branch (s): what the window does not resolve (the short waves the
        // grid aliases, the energy the linear step keeps) leaves at it, so a pool stills within seconds.
        const float kGravityDecayS = 4.0;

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

        // Whether grid texel @p ij of @p level carries body @p owner's field: inside the history's window and under
        // that body's water. A neighbour that does not stands past an edge the rings leave through (main's laplacian).
        bool CarriesField( int level, ivec2 ij, int side, float texel, int owner )
        {
            const ivec2 lower = ivec2( Previous[level].xy );
            if ( any( lessThan( ij, lower ) ) || any( greaterThanEqual( ij, lower + side ) ) )
                return false;
            return InteractionBodyAt( ( vec2( ij ) + 0.5 ) * texel ) == owner;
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
                o_Field = vec4( 0.0 ); // no water stands here; the water's neighbours see an open edge (CarriesField)
                return;
            }
            // The owner's row of WaterIceRows: the frame body index the foam row carries (WaterFoamBody.Source.w).
            const int body = int( FoamBodies[owner].Source.w + 0.5 );
            const float dt = Time.y;
            // The ring speed, held under half a texel per step at this window's texel (Wave.x is the finest window's,
            // already under it there): the explicit step below stays stable.
            const float c = dt > 0.0 ? min( Wave.x, 0.5 * texel / dt ) : Wave.x;
            // The stamp, in the world: w = the finest window's two texels (the narrowest the grid resolves), and ONE
            // ring radius for the three windows. A window whose two texels exceed w draws the same ring wHere wide,
            // its crest lobe holding the same volume (amplitude scaled by w / wHere), so a coarse window carries the
            // same ring at the same place, low and broad - never a ring of its own radius.
            const float w     = 2.0 / WaterFoamOrigin[0].z;
            const float wHere = max( w, 2.0 * texel );

            // One pass over the frame's impacts gathers both what carries the field here and what it is struck with.
            // The carry: the liquid's own velocity (FlowPad.xy) at the impacts of THIS texel's body, blended by inverse
            // square distance (Shepard; the radius keeps a texel under a body finite); a body with no impact this frame
            // carries it at its wind drift, as the foam is carried. The sources: every impact near this texel,
            // whichever body it hit (an impact is local; its body index is for its row and for the carry).
            const int impactCount = int( Time.w + 0.5 );
            vec2      flowSum     = vec2( 0.0 );
            float     flowWeight  = 0.0;
            float     strike      = 0.0; // the impulse into the rate, added after the step
            for ( int k = 0; k < impactCount; ++k )
            {
                const WaterFoamImpact impact = Impacts[k];
                const float           radius = max( impact.PositionRadius.z, 0.25 * w );
                const float           d      = distance( world, impact.PositionRadius.xy );
                if ( int( impact.PositionRadius.w + 0.5 ) == body )
                {
                    const float weight = 1.0 / ( d * d + radius * radius );
                    flowSum += weight * impact.FlowPad.xy;
                    flowWeight += weight;
                }
                // Every source is a ring on the body's waterline: the world stamp at ringR = radius from the centre,
                // (1 - 2v^2) exp(-v^2), v = (d - ringR) / w. Its d-weighted volume is zero (the first moment is odd in
                // v), so the field's mean never drifts into a standing hump; its wavelength is the stamp's (pi w), not
                // the body's, so a 2 s pulse leaves as three rings and more. A ring under two stamp widths would fold
                // over the centre: ringR >= 2 w. Every window draws it at that ringR, wHere wide, scaled by w / wHere:
                // the crest lobe |v| < 1/sqrt(2) holds 2 pi ringR w sqrt(2) e^-0.5 of the amplitude, so the windows'
                // lobes hold one volume and the vertex and the pixel find one ring whichever window they read. A
                // window whose stamp is wider than half the ring (ringR < 2 wHere) cannot hold it: there the stamp
                // folds over the centre and its volume is no longer zero (a standing hump for seconds), so that window
                // draws no ring and no wake of this body - the body is smaller than its texels resolve.
                const float ringR = max( radius, 2.0 * w );
                if ( ringR < 2.0 * wHere )
                    continue;
                if ( abs( d - ringR ) > 3.0 * wHere )
                    continue;
                const float v        = ( d - ringR ) / wHere;
                const float stamp    = w / wHere * ( 1.0 - 2.0 * v * v ) * exp( -v * v );
                const float speed    = impact.SpeedSlide.x;
                const bool  crossing = impact.SpeedSlide.y != 0.0; // its submerged share changed: it crosses the surface
                // The entry and every heave after it strike the surface: an impulse into the rate, not a height. The
                // ring rises by the volume the waterline section displaces this frame (pi radius^2 |speed| dt, up going
                // in, down coming out) over the crest lobe's area, held to kRingShareOfRadius of the body's radius per
                // whole crossing: this frame's share of it is the change of the submerged share (SpeedSlide.y), so the
                // frames of one entry (0 -> 1) sum to the cap at most. A bobbing body so radiates a ring per bob, each
                // of centimetres. A rate impulse g0 x stamp splits into two pulses of the stamp's antiderivative
                // v exp(-v^2), each g0 wHere / (2 c) high at its peak 1 / (sqrt(2) e^0.5): the rise is
                // g0 wHere / (kImpulseToRise c), so each window strikes its rise times kImpulseToRise c / wHere.
                // The ring is the water the entry PUSHES; what it THROWS is the crown, the entry's VFX system
                // (Water::EntrySplashOf, WaterImpactEffects), not this field. So the ring's surface rises no faster
                // than the crown's entry speed Wave.y (Water::kCrownEntrySpeedCmS): its whole crossing strikes at most
                // Wave.y cm/s, a rise of Wave.y w / (kImpulseToRise c), and the foam's white water over Wave.y
                // (WaterFoamUpdate, FoamCrown.x) is the bow of a wake alone.
                if ( crossing )
                {
                    const float share  = abs( impact.SpeedSlide.y );
                    const float thrown = Wave.y * w / ( kImpulseToRise * c );
                    const float cap    = min( kRingShareOfRadius * radius, thrown ) * share;
                    const float volume = radius * radius * abs( speed ) * dt / ( 2.0 * 0.8578 * ringR * w );
                    const float rise   = min( volume, cap );
                    strike += sign( speed ) * rise * kImpulseToRise * c / wHere * stamp;
                }
                // The wake: a body sliding through the liquid (SpeedSlide.zw, relative to it) piles the water on its
                // bow arc, max( 0, n . slide ), at its stagnation head slide^2 / 2g, raised at the rate the body sweeps
                // the world stamp ((slide / w)^2 of the head per second, times this frame's dt). A body held in a
                // current and a towed body give the same wake.
                const vec2  slide      = impact.SpeedSlide.zw;
                const float slideSpeed = length( slide );
                if ( slideSpeed > 0.0 && d > 0.0 )
                {
                    const float bow  = max( 0.0, dot( ( world - impact.PositionRadius.xy ) / d, slide / slideSpeed ) );
                    const float head = slideSpeed * slideSpeed / ( 2.0 * kGravityCmS2 );
                    const float rate = slideSpeed / w;
                    strike += head * rate * rate * dt * bow * stamp;
                }
            }
            const vec2 flow  = flowWeight > 0.0 ? flowSum / flowWeight : FoamBodies[owner].Drift.xy;
            const vec2 shift = flow * dt / texel; // texels the liquid moved this frame

            // The field is carried with the liquid (semi-Lagrangian, from upstream, Catmull-Rom; still water reads its
            // own texel), then steps the wave equation at c. The laplacian stays on the unshifted stencil: its error is
            // O(shift), a fifth of a texel at 150 cm/s. It sums the neighbours that carry this body's field; past the
            // edge of the history's window or of the body (no water, another body's level) the edge absorbs instead of
            // reflecting a ring back: the first-order radiation condition u_t + c u_n = 0 (Engquist-Majda) stands a
            // ghost u - (texel / c) u_t there, whose term in c^2 laplacian is -c u_t / texel per open side, taken
            // implicitly (the divide) so a texel open on every side stays stable.
            const vec2  here  = HistoryAt( level, ij, side );
            vec2        field = any( notEqual( shift, vec2( 0.0 ) ) ) ? HistoryCatmullRomAt( level, vec2( ij ) - shift, side ) : here;
            const ivec2 kNeighbours[4] = ivec2[4]( ivec2( 1, 0 ), ivec2( -1, 0 ), ivec2( 0, 1 ), ivec2( 0, -1 ) );
            float       inner = 0.0;
            float       open  = 0.0;
            for ( int n = 0; n < 4; ++n )
            {
                const ivec2 at = ij + kNeighbours[n];
                if ( CarriesField( level, at, side, texel, owner ) )
                    inner += HistoryAt( level, at, side ).r - here.r;
                else
                    open += 1.0;
            }
            field.g = ( field.g + c * c * inner / ( texel * texel ) * dt + strike ) / ( 1.0 + open * c * dt / texel );
            field.r += field.g * dt;

            // The liquid's viscosity takes the shortest wave the window holds (k = pi / texel) at its rate; honey
            // stills a ring in a second, water hardly at all. The gravity branch decays at kGravityDecayS on top.
            field *= exp( -( WaterViscousDecayOf( body, 3.14159265 / texel ) + 1.0 / kGravityDecayS ) * dt );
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
