// DesertAsset {"Kind":"Shader","Guid":"2cc3852b7cc8417bab57c6f348c5ccc2","Versions":{"SHDR":1},"Dependencies":[]}
Shader "WaterInteractionUpdate"
{
    Fragment
    {
        // THE INTERACTION FIELD'S STEP (Water/WaterInteractionField.glslh; System::WaterRenderer, "Water: Interaction",
        // recorded before "Water: Foam", which reads this frame's field as its sixth source): the rings, crowns and
        // wakes the bodies leave on the still plane, RG16F (R height cm, G its rate cm/s), in the foam's three windows.
        // Every texel steps the linear wave equation from the last frame's field, takes this frame's impacts as its
        // sources, loses its energy to the liquid's viscosity and holds nothing under ice.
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

            // The wave equation, explicit and stable: the ring speed held under half a texel per step at this
            // window's texel (Wave.x is the finest window's, already under it there).
            vec2        field = HistoryAt( level, ij, side );
            const float c     = dt > 0.0 ? min( Wave.x, 0.5 * texel / dt ) : Wave.x;
            const float laplacian = ( HistoryAt( level, ij + ivec2( 1, 0 ), side ).r + HistoryAt( level, ij - ivec2( 1, 0 ), side ).r +
                                      HistoryAt( level, ij + ivec2( 0, 1 ), side ).r + HistoryAt( level, ij - ivec2( 0, 1 ), side ).r -
                                      4.0 * field.r ) / ( texel * texel );
            field.g += c * c * laplacian * dt;

            // The sources: every impact of the frame near this texel, whichever body it hit (an impact is local;
            // its body index is for its row, not for this texel). Each one holds the surface where the body holds
            // it, so a source does not depend on the frame rate.
            const int impactCount = int( Time.w + 0.5 );
            for ( int k = 0; k < impactCount; ++k )
            {
                const WaterFoamImpact impact = Impacts[k];
                // Every source is an impulse of zero net volume over the plane, the 2D Mexican hat
                // (1 - u^2) exp(-u^2), u = d / r: the water a body pushes down inside its waterline rises around it,
                // so the field's mean never drifts into a standing hump and the pulse leaves as rings (crest,
                // trough, crest). Its width is never under two texels (the hat's zero sum needs the grid to resolve
                // it); a wider stamp in a coarse window keeps the body's own volume (radius^2 / r^2).
                const float           radius = max( impact.PositionRadius.z, 0.5 * texel );
                const float           r      = max( radius, 2.0 * texel );
                const float           d      = distance( world, impact.PositionRadius.xy );
                if ( d > 3.0 * r )
                    continue;
                const float u2       = ( d * d ) / ( r * r );
                const float hat      = ( 1.0 - u2 ) * exp( -u2 ) * ( radius * radius ) / ( r * r );
                const float speed    = impact.SpeedSlide.x;
                const float slide    = impact.SpeedSlide.y;
                const bool  crossing = impact.SpeedSlide.z != 0.0; // its submerged share changed: it crosses the surface
                // The entry and every heave after it: the waterline section moves the surface by the body's own
                // travel this frame (speed * dt), down going in, up coming out; a bobbing body so radiates a ring
                // per bob, the rings that follow the first.
                if ( crossing )
                    field.r -= speed * dt * hat;
                // The crown (D9): an entry faster than Wave.y throws the water past the waterline up at the excess
                // speed, spread over the frames the body takes to cross its own size (speed * dt / radius of it).
                if ( crossing && speed > Wave.y )
                    field.g -= ( speed - Wave.y ) * min( speed * dt / radius, 1.0 ) * hat;
                // The wake: a sliding body is a moving pressure; its stagnation head slide^2 / 2g presses the
                // surface under it, the same zero-sum stamp, at the rate the body sweeps its own width.
                if ( slide > 0.0 )
                    field.g -= ( slide * slide / ( 2.0 * kGravityCmS2 ) ) * ( slide / radius ) * hat;
            }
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
