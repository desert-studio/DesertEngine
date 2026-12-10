// DesertAsset {"Kind":"Shader","Guid":"bfb6f16ce052412cb6dc16e913525849","Versions":{"SHDR":1},"Dependencies":[]}
// Landscape grass (GRASS-GPU; UE: ALandscapeProxy::UpdateGrass + FAsyncGrassBuilder::Build, LandscapeGrass.cpp:
// 2378-2520, its grid branch, ported to one thread per grid cell). The grid is WORLD-aligned (cell = sqrt(1e6 /
// Density) cm), so a cell grows the same instance from every camera position; its seed is a hash of the cell.
// GRASS-TILE-1, BUILT ONCE PER WORLD TILE, CULLED PER VIEW (UE LandscapeGrass.cpp: FAsyncGrassBuilder builds a
// component's instances once into its HISM, grass.MaxCreatePerFrame budgets the builds, and every view only culls,
// LODs and fades the HISM's instances): the grid is cut into world tiles of kTileCells x kTileCells cells, and a
// tile's instances - everything about an instance the view does not change - are built once into the variety's
// tile pool (TilePool, pages of kTilePageRecords records handed out by TileWords' free-page stack) and kept while
// the tile stays within the cull radius (VarietyGpu's level rings). The build (Count, Allocate, Write) keeps
// a cell's instance when its bilinear layer weight lies in AllowedDensityRange and beats the cell's random draw
// (UE's RandomStream.GetFraction), its patches let it grow, and its fade draw beats the field's share at the nearest
// the tile is built for (TileEntries' w): the thinning below is nested, so an instance dropped there is dropped at
// every farther view - and the renderer rebuilds a tile the eye comes nearer than that.
// GRASS-REACH-SLOTS, THE TILE'S LEVEL (GrassTileLevels.hpp; Ghost of Tsushima's farther tiles, twice as wide with as
// many blades): a level-L tile covers 2^L x 2^L level-0 tiles with the same 32 x 32 threads; each thread owns a block
// of 2^L x 2^L cells and builds the one cell of it the thinning keeps longest (LevelCell). The fade draw is
// stratified (FadeDraw), so a share of at most 4^-L keeps exactly that cell of each block and nothing else: the
// level tile holds the records the level-0 tiles under it would, and the cull reads no level.
// THE VIEW LAW (GRASS-VIEW-LAW-1; UE landscape grass: a component's instances are built once, every view culls,
// LODs and fades them per frame) is not here: the build writes each cluster's chunk (WriteTileChunk) and
// GrassCull.shader applies the law per view and frame to the records of the chunks a view meets (GrassViewLaw:
// the distance thinning, the screen-width floor, the far LOD, the blade's widening and lowering, a mesh's
// level and shrink), writes the instance into its row of Instances (REGRESS-CACHE-1: a row of the lists'
// regions, Common/GrassVarietyRows.glslh THE ROWS) and appends that row to the camera's, the cascades' and the
// full list (FullIds, the union RT and the list-less draws read). Turning or stepping the view rebuilds nothing;
// only a tile entering the radius or a nearer view than it was built for builds.
Shader "GrassGenerate"
{
    Compute
    {
        LocalSize(8, 8, 1);

        #include <Common/GrassFieldShare.glslh>
        #include <Common/GrassVarietyRows.glslh>

        ReadBuffer(0) Field
        {
            uint FieldData[]; // GrassFieldLayout (LandscapeGrassField.hpp)
        };
        #define GRASS_FIELD_WORD( i ) FieldData[i]
        #include <Common/GrassTileRecord.glslh>


        ReadBuffer(1) Params
        {
            GrassParams GrassParamsData[];
        };

        // GRASS-VIEW-LAW-1: the build's chunks, one per (tile slot, cluster) (Common/GrassVarietyRows.glslh, the
        // chunk contract): Write writes a built cluster's, Free empties a freed slot's; the view law reads them.
        // Word 2 of the header = the chunks it has room for (GrassRenderer VarietyGpu::Chunks, made with the pool).
        Buffer(8) Chunks
        {
            uint GrassChunkData[];
        };

        // GRASS-TILE-1, THE TILE POOL: kTilePoolWords uvec4 per record (TileRecord: StoreRecord, Common/GrassTileRecord.glslh GrassPackRecord), in
        // pages of kTilePageRecords records; a tile holds up to kTilePages of them (its TileWords header).
        // GRASS-VRAM-BUDGET-1: the binding is the pool's segment table (Common/GrassVarietyRows.glslh, THE POOL'S
        // SEGMENTS): per segment of kGrassTileSegmentPages pages the device address of its buffer, which StoreRecord
        // writes through.
        ReadBuffer(10) TilePool
        {
            uvec2 TileSegmentData[];
        };

        // The pool's bookkeeping: [0] the free pages' count, [1, 1 + Pool.x) the free-page stack (room for every page
        // the pool can grow to), then per tile slot
        // kTileHeaderWords: the build's candidates, the pages held, 0, 0, the candidates' root box (min xyz, max xyz,
        // OrderedBits), 0 x 6, the pages held (kTilePages words from kTilePageWord), then its clusters' (from
        // kTileClusterWord: count, first record, root box).
        Buffer(11) TileWords
        {
            uint TileWordsData[];
        };

        // This frame's tile table, every tile-building variety's run of it (GrassRenderer m_TileTable,
        // CPU-GRASS-POOL-2): at Base.x x = the pool's generation (TileFeedback's mark), then each mode's entries
        // from Mode.y - Free: x = slot; Count / Allocate / Write (a build entry, GrassPackTileBuild): x = slot |
        // level << kTileLevelShift, y, z = the tile (its index in tiles of its level), w = the nearest the tile is
        // built for (float bits, cm); Cull: x = slot.
        ReadBuffer(12) Tiles
        {
            uvec4 TileEntries[];
        };

        // Per frame in flight, read back FramesInFlight frames later, kGrassTileFeedbackWords per variety from
        // Base.y (GrassRenderer m_TileFeedback): [0] the pool generation that wrote it, [1] the tiles whose pages
        // ran out, [2] the most pages in use.
        Buffer(13) TileFeedback
        {
            uint TileFeedbackData[];
        };

        // Mirrors Graphic::System::GrassGeneratePush (GrassRenderer.cpp).
        PushConstant PushConstants
        {
            uvec4 Mode; // x = kMode*, y = this mode's first entry in Tiles, z = its entries (Init: the tile slots),
                        // w = the pool's pages
            uvec4 Pool; // GRASS-VRAM-BUDGET-1: x = the free-page stack's room (the most pages the pool can grow to;
                        // the tile headers follow the stack), y = the first page this frame's growth adds, z = the
                        // pages it adds (Free pushes them on the stack), w = 0
            uvec4 Base; // CPU-GRASS-POOL-2, the tile table and the feedback are shared by every variety: x = this
                        // variety's header entry in Tiles (Mode.y counts from the table's start), y = its first
                        // TileFeedback word, z = its first TileWords word (CPU-GRASS-POOL-3: the words are a
                        // range of the shared words pool, GrassRenderer m_TileWordsPool), w = 0
            uvec4 Ranges; // CPU-GRASS-POOL-7, the bindings are shared pools: x = this variety's record of Params,
                          // y = its first word of Chunks, z = its first entry of TilePool (the segment tables), w = 0
        };

        // GrassRenderer.cpp kGrassTileMode*.
        const uint kModeInit     = 0u;
        const uint kModeFree     = 1u;
        const uint kModeCount    = 2u;
        const uint kModeAllocate = 3u;
        const uint kModeWrite    = 4u;
        // Mirror GrassRenderer.cpp kGrassTile*.
        const uint kTileCells       = 32u;
        const uint kTilePageRecords = kGrassTilePageRecords;
        const uint kTilePages       = kTileCells * kTileCells / kTilePageRecords;
        const uint kTilePageWord    = 16u;
        const uint kTilePoolWords   = kGrassTilePoolWords;
        // GRASS-TILE-2, a tile's clusters: kTileClusterCells^2 cells, one build thread group (LocalSize) each; per
        // cluster kTileClusterWords header words from kTileClusterWord: its records, its first record in the tile,
        // its root box (min xyz, max xyz, OrderedBits).
        const uint kTileClusterCells = 8u;
        const uint kTileClusterSide  = kTileCells / kTileClusterCells;
        const uint kTileClusters     = kTileClusterSide * kTileClusterSide;
        const uint kTileClusterWord  = 32u;
        const uint kTileClusterWords = 8u;
        const uint kTileHeaderWords  = kTileClusterWord + kTileClusters * kTileClusterWords;
        // The tallest a blade's clump makes it (the build's clumpHeight, r.Clump).
        const float kMaxClumpHeight = 1.3;
        // GrassTileLevels.hpp (shader constants, GrassLayout.hpp): a build entry's level sits above
        // kTileLevelShift bits of slot; the coarsest level; the base-4 digits of the fade draw (k < 4^kFadeDigits,
        // the record's unorm16).
        const uint kTileLevelShift = GRASS_TILE_LEVEL_SHIFT;
        const uint kTileSlotMask   = ( 1u << kTileLevelShift ) - 1u;
        const uint kTileMaxLevel   = GRASS_TILE_MAX_LEVEL;
        const uint kFadeDigits     = GRASS_FADE_DIGITS;

        // The build's cluster (Count: its count and box; Write: its records' fade draws, ranked).
        shared uint  s_ClusterScale;
        shared uint  s_ClusterCount;
        shared uint  s_ClusterBox[6];
        shared float s_Fade[64];

        uint Hash( uint x )
        {
            x ^= x >> 16u; x *= 0x7feb352du; x ^= x >> 15u; x *= 0x846ca68bu; x ^= x >> 16u;
            return x;
        }
        float Fraction( inout uint state )
        {
            state = Hash( state + 0x9e3779b9u );
            return float( state >> 8u ) * ( 1.0 / 16777216.0 );
        }

        // Smooth value noise in 0..1 at world XZ over @p size cm cells, two octaves.
        float Lattice( ivec2 c, uint seed )
        {
            return float( Hash( uint( c.x ) * 0x27d4eb2du ^ uint( c.y ) * 0x165667b1u ^ seed ) >> 8u ) *
                   ( 1.0 / 16777216.0 );
        }
        float ValueNoise( vec2 at, uint seed )
        {
            ivec2 c = ivec2( floor( at ) );
            vec2  f = at - floor( at );
            f       = f * f * ( 3.0 - 2.0 * f );
            return mix( mix( Lattice( c, seed ), Lattice( c + ivec2( 1, 0 ), seed ), f.x ),
                        mix( Lattice( c + ivec2( 0, 1 ), seed ), Lattice( c + ivec2( 1, 1 ), seed ), f.x ), f.y );
        }
        float PatchNoise( vec2 world, float size, uint seed )
        {
            return ( 2.0 * ValueNoise( world / size, seed ) + ValueNoise( world * 2.0 / size, seed ^ 0x5bd1e995u ) ) /
                   3.0;
        }

        // The rotation of an orthonormal basis (Shepperd's), and back.
        vec4 QuatFromBasis( mat3 m )
        {
            float trace = m[0][0] + m[1][1] + m[2][2];
            if ( trace > 0.0 )
            {
                float s = sqrt( trace + 1.0 ) * 2.0;
                return vec4( ( m[1][2] - m[2][1] ) / s, ( m[2][0] - m[0][2] ) / s, ( m[0][1] - m[1][0] ) / s, 0.25 * s );
            }
            if ( m[0][0] > m[1][1] && m[0][0] > m[2][2] )
            {
                float s = sqrt( 1.0 + m[0][0] - m[1][1] - m[2][2] ) * 2.0;
                return vec4( 0.25 * s, ( m[1][0] + m[0][1] ) / s, ( m[2][0] + m[0][2] ) / s, ( m[1][2] - m[2][1] ) / s );
            }
            if ( m[1][1] > m[2][2] )
            {
                float s = sqrt( 1.0 + m[1][1] - m[0][0] - m[2][2] ) * 2.0;
                return vec4( ( m[1][0] + m[0][1] ) / s, 0.25 * s, ( m[2][1] + m[1][2] ) / s, ( m[2][0] - m[0][2] ) / s );
            }
            float s = sqrt( 1.0 + m[2][2] - m[0][0] - m[1][1] ) * 2.0;
            return vec4( ( m[2][0] + m[0][2] ) / s, ( m[2][1] + m[1][2] ) / s, 0.25 * s, ( m[0][1] - m[1][0] ) / s );
        }

        // Draws in [0, 1) on the pool's 16-bit grid (rounded down: they stay below 1 and pack exactly).
        vec2 OnUnorm16( vec2 v )
        {
            return floor( v * 65535.0 ) / 65535.0;
        }

        // GRASS-REACH-SLOTS, THE STRATIFIED FADE DRAW (GrassTileLevels.hpp). A level-l block is 2^l x 2^l cells of the
        // world grid (a level-0 block is a cell); block b of level l lies in block b >> 1 of level l + 1 (the shift
        // is arithmetic: negative blocks round down). The key of a block: a hash of its coordinates, its level and the
        // variety's seed (the one a cell's state starts from, PlaceCell), salted apart from the cell's own state. The
        // salt (BlockSalt) is the level's and the seed's, taken once per level: a key is then one hash.
        uint BlockSalt( uint level, uint seed )
        {
            return Hash( seed ^ ( level + 1u ) * 0x9e3779b9u );
        }
        uint BlockKey( ivec2 block, uint salt )
        {
            return Hash( ( uint( block.x ) * 0x85ebca6bu ^ uint( block.y ) * 0xc2b2ae35u ) + salt );
        }
        // The sibling @p index (0..3: x + 2 z within the parent) of the level-@p level blocks of parent block
        // @p parent (of level @p level + 1).
        ivec2 ChildBlock( ivec2 parent, uint index )
        {
            return ( parent << 1 ) + ivec2( int( index & 1u ), int( index >> 1u ) );
        }
        // The rank (0..3) of block @p block among the four blocks of its parent (keys salted with @p salt, its
        // level's BlockSalt): the siblings with a smaller key, an equal key ranked by the sibling index. The four
        // ranks are 0..3 once each.
        uint BlockRank( ivec2 block, uint salt )
        {
            ivec2 parent = block >> 1;
            uint  own    = uint( block.x - ( parent.x << 1 ) ) + 2u * uint( block.y - ( parent.y << 1 ) );
            uint  key    = BlockKey( block, salt );
            uint  rank   = 0u;
            for ( uint j = 0u; j < 4u; ++j )
            {
                if ( j == own )
                    continue;
                uint other = BlockKey( ChildBlock( parent, j ), salt );
                if ( other < key || ( other == key && j < own ) )
                    ++rank;
            }
            return rank;
        }
        // The fade draw of @p cell: k = sum over l = 1 .. kFadeDigits of r_l x 4^(kFadeDigits - l), r_l the rank of the
        // cell's level-(l-1) block in its level-l block. k / 65535 < s <= 4^-L holds only where r_1 .. r_L are 0: one
        // cell of each level-L block.
        uint FadeDraw( ivec2 cell, uint seed )
        {
            uint k = 0u;
            for ( uint l = 1u; l <= kFadeDigits; ++l )
                k |= BlockRank( cell >> int( l - 1u ), BlockSalt( l - 1u, seed ) ) << ( 2u * ( kFadeDigits - l ) );
            return k;
        }
        // The cell of level-@p level block @p block whose draw is the block's least: from the block down to a cell,
        // the child of rank 0 at each step (the least key, the lower index on a tie - BlockRank's order). The bound is
        // the coarsest level, so the loop has one trip count; @p level is uniform over the build's group.
        ivec2 LevelCell( ivec2 block, uint level, uint seed )
        {
            for ( uint l = kTileMaxLevel; l > 0u; --l )
            {
                if ( l > level )
                    continue;
                uint salt    = BlockSalt( l - 1u, seed );
                uint best    = 0u;
                uint bestKey = BlockKey( ChildBlock( block, 0u ), salt );
                for ( uint j = 1u; j < 4u; ++j )
                {
                    uint key = BlockKey( ChildBlock( block, j ), salt );
                    if ( key < bestKey )
                    {
                        best    = j;
                        bestKey = key;
                    }
                }
                block = ChildBlock( block, best );
            }
            return block;
        }

        // Record @p r into the pool at @p at, its root relative to its cluster's root box @p lo .. @p hi (Common/
        // GrassTileRecord.glslh GrassPackRecord, MEM-BUDGET2 D11).
        void StoreRecord( uint at, TileRecord r, vec3 lo, vec3 hi )
        {
            GrassQuads quads = GrassQuads( TileSegmentData[Ranges.z + at / kGrassTileSegmentRecords] );
            uint       quad  = GrassSegmentRecord( at ) * kTilePoolWords;
            uvec4      a, b;
            GrassPackRecord( r, lo, hi, a, b );
            quads.Quads[quad]      = a;
            quads.Quads[quad + 1u] = b;
        }

        // Floats as uints that order like them (the tile box's atomicMin / atomicMax), and back.
        uint OrderedBits( float f )
        {
            uint u = floatBitsToUint( f );
            return ( u & 0x80000000u ) != 0u ? ~u : u | 0x80000000u;
        }
        float FromOrderedBits( uint u )
        {
            return uintBitsToFloat( ( u & 0x80000000u ) != 0u ? u & 0x7fffffffu : ~u );
        }
        uint HeaderBase()
        {
            return 1u + Pool.x;
        }
        uint InitialHeaderWord( uint word )
        {
            return word >= 4u && word < 7u ? 0xffffffffu : 0u;
        }

        // THE BUILD (GRASS-TILE-1): the view-independent instance of @p cell, kept when its fade draw (FadeDraw)
        // beats the tile's share @p tileShare (GrassFieldShareAt at the nearest the tile is built for) - the
        // generation's own rules, moved.
        bool PlaceCell( ivec2 cell, GrassParams p, float tileShare, out TileRecord r )
        {
            r.Clump = 1.0;
            uint  state = Hash( uint( cell.x ) * 0x8da6b343u ^ uint( cell.y ) * 0xd8163841u ^ p.Info.w );
            // The lens share's draw (below): a hash of its own, so the share does not reshuffle the cell's jitter,
            // scale or rotation.
            uint  thin     = Hash( state ^ 0x5bd1e995u );
            float thinDraw = Fraction( thin );

            // UE's grid branch: the cell centre plus up to PlacementJitter half-cells.
            float cellSize = p.Cull.z;
            vec2  jitter   = vec2( Fraction( state ), Fraction( state ) ) * 2.0 - 1.0;
            vec2  world    = ( vec2( cell ) + 0.5 + jitter * p.Cull.w ) * cellSize;
            if ( p.Spread.x > 0.0 )
            {
                // Scatter: the blade strays past its own cell, so the field is no longer one stalk per cell.
                float angle = Fraction( state ) * 6.28318530718;
                float reach = sqrt( Fraction( state ) ) * p.Spread.x;
                world += vec2( cos( angle ), sin( angle ) ) * reach * cellSize;
            }

            uint  flags = floatBitsToUint( p.ScaleX.w );
            bool  blade = ( flags & kFlagBlade ) != 0u;
            uint  clumpSeed = 0u;
            if ( blade )
            {
                // The nearest clump point of the 3x3 clump cells around the blade; the blade moves towards it.
                vec2  clumpCell = floor( world / p.Blade.y );
                float best      = 3.0e38;
                vec2  clumpAt   = world;
                for ( int dz = -1; dz <= 1; ++dz )
                    for ( int dx = -1; dx <= 1; ++dx )
                    {
                        ivec2 c  = ivec2( clumpCell ) + ivec2( dx, dz );
                        uint  h  = Hash( uint( c.x ) * 0x27d4eb2du ^ uint( c.y ) * 0x165667b1u ^ ( p.Info.w * 0x9e3779b9u ) );
                        uint  hs = h;
                        vec2  at = ( vec2( c ) + vec2( Fraction( hs ), Fraction( hs ) ) ) * p.Blade.y;
                        float d  = dot( at - world, at - world );
                        if ( d < best )
                        {
                            best      = d;
                            clumpSeed = h;
                            clumpAt   = at;
                        }
                    }
                world = mix( world, clumpAt, p.Blade.w );
            }

            float height, weight;
            if ( !SampleField( world, p.Info.x, height, weight ) )
                return false;
            float keep = Fraction( state );
            // Patchiness: broad world patches, denser and sparser, thin up to that share of the blades.
            float patchy = weight;
            if ( p.Spread.y > 0.0 )
                patchy *= 1.0 - p.Spread.y * PatchNoise( world, p.Spread.z, p.Info.w );
            // Patches: the variety grows only where its own world noise rises above the share it leaves bare,
            // fading in over Softness at a patch's rim (UE: a noise term in the landscape grass output's weight).
            if ( p.Patches.x < 1.0 )
            {
                float rim = 1.0 - p.Patches.x;
                float rimBand = 0.5 * p.Patches.z;
                patchy *= smoothstep( rim - rimBand, rim + rimBand + 1.0e-4,
                                      PatchNoise( world, p.Patches.y, floatBitsToUint( p.Patches.w ) ) );
            }
            if ( !( weight > p.Range.x && weight <= p.Range.y && patchy >= keep ) )
                return false;


            // The draw the view's thinning drops the instance by (GrassCull.shader GrassViewLaw): the stratified draw
            // (FadeDraw), k / 65535 - on the pool's grid as it is, so the record's unorm16 stores k exactly. The tile
            // keeps only the instances its nearest view can keep (the thinning is nested). The state's draw that was
            // the fade draw is still taken, so the scale and rotation below keep their numbers.
            Fraction( state );
            r.Fade = float( FadeDraw( cell, p.Info.w ) ) / 65535.0;
            r.Thin = OnUnorm16( vec2( thinDraw, 0.0 ) ).x;
            if ( r.Fade >= tileShare )
                return false;
            // UE FGrassBuilderBase::GetRandomScale (Z is up, the engine's Y).
            float maxBias = ( flags & kFlagWeightAttenuates ) != 0u ? mix( 1.0 - p.Range.z, 1.0, weight ) : 1.0;
            float rx      = Fraction( state ) * maxBias;
            float ry      = Fraction( state ) * maxBias;
            float rz      = Fraction( state ) * maxBias;
            vec3  scale;
            if ( p.ScaleX.z < 0.5 )
                scale = vec3( mix( p.ScaleX.x, p.ScaleX.y, rx ) );
            else if ( p.ScaleX.z < 1.5 )
                scale = vec3( mix( p.ScaleX.x, p.ScaleX.y, rx ), mix( p.ScaleZ.x, p.ScaleZ.y, rz ),
                              mix( p.ScaleY.x, p.ScaleY.y, ry ) );
            else
                scale = vec3( mix( p.ScaleX.x, p.ScaleX.y, rx ), mix( p.ScaleZ.x, p.ScaleZ.y, rz ),
                              mix( p.ScaleX.x, p.ScaleX.y, rx ) );
            float yaw = ( flags & kFlagRandomRotation ) != 0u ? Fraction( state ) * 6.28318530718 : 0.0;
            vec3  draws = vec3( 0.0 );
            if ( blade )
            {
                float clumpYaw    = Fraction( clumpSeed ) * 6.28318530718;
                float clumpHeight = mix( 0.7, kMaxClumpHeight, Fraction( clumpSeed ) );
                float clumpTint   = Fraction( clumpSeed );
                // The facing turns towards the clump's by the shorter arc.
                float turn = mod( clumpYaw - yaw + 3.14159265359, 6.28318530718 ) - 3.14159265359;
                yaw += turn * p.Blade.z;
                // The blade's own facing back on top of its clump's (GoT: per-blade random facing).
                if ( p.Lean.y > 0.0 )
                    yaw += ( Fraction( state ) * 2.0 - 1.0 ) * p.Lean.y;
                r.Clump = mix( 1.0, clumpHeight, p.Blade.z );
                draws = vec3( Fraction( state ), Fraction( state ), mix( Fraction( state ), clumpTint, p.Blade.z ) );
            }
            float c = cos( yaw ), s = sin( yaw );
            mat3  basis = mat3( vec3( c, 0.0, -s ), vec3( 0.0, 1.0, 0.0 ), vec3( s, 0.0, c ) );
            if ( blade && p.Lean.x > 0.0 )
            {
                // Tilt (GoT): the whole blade turns off its up axis by up to Tilt, about a horizontal axis of its
                // own, so roots no longer all rise upright and the leans of neighbours differ in direction.
                float azimuth = Fraction( state ) * 6.28318530718;
                float angle   = Fraction( state ) * p.Lean.x;
                vec3  axis    = vec3( cos( azimuth ), 0.0, sin( azimuth ) );
                float ca = cos( angle ), sa = sin( angle );
                mat3  axisCross = mat3( vec3( 0.0, axis.z, -axis.y ), vec3( -axis.z, 0.0, axis.x ),
                                        vec3( axis.y, -axis.x, 0.0 ) );
                mat3  tilt = mat3( ca ) + sa * axisCross + ( 1.0 - ca ) * outerProduct( axis, axis );
                basis      = tilt * basis;
            }
            if ( ( flags & kFlagAlignToSurface ) != 0u )
            {
                // UE ApplyNormalAlignmentTransform: up becomes the ground normal.
                vec3 up    = FieldNormal( world, p.Info.x, height );
                vec3 right = normalize( cross( up, vec3( 0.0, 0.0, 1.0 ) ) );
                mat3 align = mat3( right, up, cross( right, up ) );
                basis      = align * basis;
            }
            r.Position = vec3( world.x, height, world.y );
            // On the record's grid (GrassOnHalf): the chunk's largest scale is the one the cull reads back.
            r.Scale    = vec3( GrassOnHalf( scale.x ), GrassOnHalf( scale.y ), GrassOnHalf( scale.z ) );
            r.Clump    = GrassOnHalf( r.Clump );
            r.Rotation = QuatFromBasis( basis );
            r.Draws    = vec3( OnUnorm16( draws.xy ), OnUnorm16( vec2( draws.z, 0.0 ) ).x );
            return true;
        }

        // Record @p slot of the tile whose header is at @p header: its index in the pool.
        uint TileRecordAt( uint header, uint slot )
        {
            return TileWordsData[Base.z + header + kTilePageWord + slot / kTilePageRecords] * kTilePageRecords +
                   slot % kTilePageRecords;
        }

        // GRASS-VIEW-LAW-1, THE BUILD'S CHUNK of cluster @p cluster (its header words) of the tile at @p header, chunk
        // @p chunk of Chunks (Common/GrassVarietyRows.glslh, the chunk contract): its records' root box, the largest
        // axis scale @p scale of its records (RecordScale bits), its first record in the pool, its count and the page
        // its run continues on. A run is one cluster's, at most one page long, so it spans two pages at most.
        void WriteTileChunk( uint header, uint cluster, uint chunk, uint scale )
        {
            uint first = TileWordsData[Base.z + cluster + 1u];
            uint room  = TileWordsData[Base.z + header + 1u] * kTilePageRecords;
            uint count = first < room ? min( TileWordsData[Base.z + cluster], room - first ) : 0u;
            uint at    = Ranges.y + GrassChunkAt( chunk );
            for ( uint i = 0u; i < 6u; ++i )
                GrassChunkData[at + kGrassChunkBoxWord + i] = floatBitsToUint( FromOrderedBits( TileWordsData[Base.z + cluster + 2u + i] ) );
            GrassChunkData[at + kGrassChunkScaleWord] = scale;
            GrassChunkData[at + kGrassChunkFirstWord] = count != 0u ? TileRecordAt( header, first ) : 0u;
            uint next = first / kTilePageRecords + 1u;
            GrassChunkData[at + kGrassChunkPageWord] =
                 count != 0u && next < kTilePages ? TileWordsData[Base.z + header + kTilePageWord + next] : 0u;
            GrassChunkData[at + kGrassChunkCountWord] = count;
            // The chunk's records are new: GrassCull laws them anew (the chunk contract's law words), and its tile's
            // rows are laid out again (GRASS-STABLE, the chunk contract's Chunks header w).
            GrassChunkData[at + kGrassChunkLawWord] = 0u;
            GrassChunkData[Ranges.y + kGrassChunkRowsGenWord] = 0u;
        }

        // Tile slot @p slot's node (Common/GrassVarietyRows.glslh, the tiles' nodes): past the chunks' room.
        uint TileNodeAt( uint slot )
        {
            return GrassTileNodeAt( GrassChunkData[Ranges.y + 2u], slot );
        }

        // FPS-GRASS-CULL-GPU2, THE TILE'S NODE, by each of its clusters' writers (the tile at @p header, slot
        // @p slot): the largest scale @p scale of the cluster's chunk grows the node's (atomicMax on the float's
        // bits, which order as the non-negative floats do; Count left it 0), and the first cluster copies the
        // tile's root box - the union Count grew of every cluster's box, so it holds each chunk's box
        // (FromOrderedBits keeps the order).
        void WriteTileNode( uint header, uint slot, uint scale )
        {
            uint at = Ranges.y + TileNodeAt( slot );
            atomicMax( GrassChunkData[at + kGrassTileNodeScaleWord], scale );
            if ( gl_WorkGroupID.x != 0u || gl_WorkGroupID.y != 0u )
                return;
            for ( uint i = 0u; i < 6u; ++i )
            {
                uint box               = TileWordsData[Base.z + header + 4u + i];
                GrassChunkData[at + i] = floatBitsToUint( FromOrderedBits( box ) );
            }
        }

        // The largest axis scale record @p r can draw at before the view law widens it (GrassViewLaw: a blade's
        // height takes its clump's, a mesh only shrinks).
        float RecordScale( TileRecord r, GrassParams p )
        {
            float clump = ( floatBitsToUint( p.ScaleX.w ) & kFlagBlade ) != 0u ? r.Clump : 1.0;
            return max( r.Scale.x, max( r.Scale.y * clump, r.Scale.z ) );
        }

        void main()
        {
            GrassParams p    = GrassParamsData[Ranges.x];
            uint        serial = gl_WorkGroupID.x * 64u + gl_LocalInvocationIndex;
            if ( Mode.x == kModeInit )
            {
                // A new (or grown and reset) pool: every page free, every slot empty, every chunk empty - a reset pool
                // keeps its chunk buffer, whose counts would name records of pages handed out again.
                if ( serial == 0u )
                {
                    TileWordsData[Base.z + 0] = Mode.w;
                    GrassChunkData[Ranges.y + kGrassChunkRowsGenWord] = 0u;
                }
                if ( serial < Mode.w )
                    TileWordsData[Base.z + 1u + serial] = serial;
                if ( serial < Mode.z * kTileHeaderWords )
                    TileWordsData[Base.z + HeaderBase() + serial] = InitialHeaderWord( serial % kTileHeaderWords );
                if ( serial < Mode.z * kTileClusters )
                    GrassChunkData[Ranges.y + GrassChunkAt( serial ) + kGrassChunkCountWord] = 0u;
                // Every slot's node empty (the chunk contract's tiles' nodes).
                if ( serial < Mode.z )
                    GrassChunkData[Ranges.y + TileNodeAt( serial ) + kGrassTileNodeScaleWord] = 0u;
                return;
            }
            if ( Mode.x == kModeFree )
            {
                // GRASS-VRAM-BUDGET-1: the pages a grown pool's new segments add go on the stack, free; no tile is
                // built again and no record moves.
                if ( serial < Pool.z )
                    TileWordsData[Base.z + 1u + atomicAdd( TileWordsData[Base.z + 0], 1u )] = Pool.y + serial;
                // A tile left the radius or is rebuilt: its pages go back on the stack, its slot is emptied.
                if ( serial >= Mode.z )
                    return;
                uint header = HeaderBase() + TileEntries[Mode.y + serial].x * kTileHeaderWords;
                uint held   = TileWordsData[Base.z + header + 1u];
                uint at     = atomicAdd( TileWordsData[Base.z + 0], held );
                for ( uint k = 0u; k < held; ++k )
                    TileWordsData[Base.z + 1u + at + k] = TileWordsData[Base.z + header + kTilePageWord + k];
                // Its chunks are emptied too: the view law reads no record of a freed slot.
                for ( uint c = 0u; c < kTileClusters; ++c )
                    GrassChunkData[Ranges.y + GrassChunkAt( TileEntries[Mode.y + serial].x * kTileClusters + c ) +
                                   kGrassChunkCountWord] = 0u;
                uint node = Ranges.y + TileNodeAt( TileEntries[Mode.y + serial].x );
                GrassChunkData[node + kGrassTileNodeScaleWord] = 0u;
                // The freed slot's rows go back to the layout (GRASS-STABLE, the chunk contract's Chunks header w).
                GrassChunkData[Ranges.y + kGrassChunkRowsGenWord] = 0u;
                for ( uint w = 0u; w < kTilePageWord; ++w )
                    TileWordsData[Base.z + header + w] = InitialHeaderWord( w );
                return;
            }
            if ( Mode.x == kModeAllocate )
            {
                // The pages the counted candidates need, popped off the stack; none left: the tile holds none and
                // TileFeedback tells the renderer to grow the pool.
                if ( serial >= Mode.z )
                    return;
                uint header = HeaderBase() + ( TileEntries[Mode.y + serial].x & kTileSlotMask ) * kTileHeaderWords;
                uint count  = min( TileWordsData[Base.z + header], kTilePages * kTilePageRecords );
                uint needed = ( count + kTilePageRecords - 1u ) / kTilePageRecords;
                TileFeedbackData[Base.y] = TileEntries[Base.x].x;
                // Each cluster's run of the tile's records, in cluster order.
                uint first = 0u;
                for ( uint c = 0u; c < kTileClusters; ++c )
                {
                    uint word                = header + kTileClusterWord + c * kTileClusterWords;
                    TileWordsData[Base.z + word + 1u] = first;
                    first += TileWordsData[Base.z + word];
                }
                if ( needed == 0u )
                    return;
                uint top = atomicAdd( TileWordsData[Base.z + 0], 0u - needed );
                if ( int( top ) < int( needed ) )
                {
                    atomicAdd( TileWordsData[Base.z + 0], needed );
                    atomicAdd( TileFeedbackData[Base.y + 1u], 1u );
                    return;
                }
                for ( uint k = 0u; k < needed; ++k )
                    TileWordsData[Base.z + header + kTilePageWord + k] =
                         TileWordsData[Base.z + 1u + top - needed + k];
                TileWordsData[Base.z + header + 1u] = needed;
                atomicMax( TileFeedbackData[Base.y + 2u], Mode.w - ( top - needed ) );
                return;
            }
            if ( Mode.x == kModeCount || Mode.x == kModeWrite )
            {
                // One thread group per cluster (8 x 8 cells), kTileClusterSide squared per tile, one tile per z. No
                // return before the barriers: the mode and the entry are uniform over the group.
                // A level-L tile's thread owns a block of 2^L x 2^L cells (y, z: the tile in tiles of its level) and
                // builds the cell of it the thinning keeps longest (LevelCell).
                uvec4 entry   = TileEntries[Mode.y + gl_WorkGroupID.z];
                uint  tile    = entry.x & kTileSlotMask;
                uint  level   = entry.x >> kTileLevelShift;
                uint  header  = HeaderBase() + tile * kTileHeaderWords;
                uint  cluster = header + kTileClusterWord +
                               ( gl_WorkGroupID.y * kTileClusterSide + gl_WorkGroupID.x ) * kTileClusterWords;
                ivec2 block   = ivec2( int( entry.y ), int( entry.z ) ) * int( kTileCells ) + ivec2( gl_GlobalInvocationID.xy );
                ivec2 cell    = LevelCell( block, level, p.Info.w );
                const GrassFieldShare built =
                     GrassFieldShareAt( uintBitsToFloat( entry.w ), p.Cull.x, p.Cull.y, p.Spread.w );
                TileRecord r;
                bool       placed = PlaceCell( cell, p, min( built.Kept, built.Floor ), r );
                uint       lane   = gl_LocalInvocationIndex;
                if ( Mode.x == kModeCount )
                {
                    // The cluster's count and root box in shared memory, then once into its header words and the
                    // tile's.
                    if ( lane == 0u )
                    {
                        s_ClusterCount = 0u;
                        for ( uint i = 0u; i < 3u; ++i )
                        {
                            s_ClusterBox[i]      = 0xffffffffu;
                            s_ClusterBox[3u + i] = 0u;
                        }
                    }
                    barrier();
                    if ( placed )
                    {
                        atomicAdd( s_ClusterCount, 1u );
                        for ( uint i = 0u; i < 3u; ++i )
                        {
                            atomicMin( s_ClusterBox[i], OrderedBits( r.Position[i] ) );
                            atomicMax( s_ClusterBox[3u + i], OrderedBits( r.Position[i] ) );
                        }
                    }
                    barrier();
                    if ( lane == 0u )
                    {
                        // The tile's node starts empty: Write's clusters grow its scale (a rebuilt slot's old one
                        // would otherwise stand under the max).
                        if ( gl_WorkGroupID.x == 0u && gl_WorkGroupID.y == 0u )
                            GrassChunkData[Ranges.y + TileNodeAt( tile ) + kGrassTileNodeScaleWord] = 0u;
                        TileWordsData[Base.z + cluster] = s_ClusterCount;
                        for ( uint i = 0u; i < 6u; ++i )
                            TileWordsData[Base.z + cluster + 2u + i] = s_ClusterBox[i];
                        if ( s_ClusterCount != 0u )
                        {
                            atomicAdd( TileWordsData[Base.z + header], s_ClusterCount );
                            for ( uint i = 0u; i < 3u; ++i )
                            {
                                atomicMin( TileWordsData[Base.z + header + 4u + i], s_ClusterBox[i] );
                                atomicMax( TileWordsData[Base.z + header + 7u + i], s_ClusterBox[3u + i] );
                            }
                        }
                    }
                    return;
                }
                // Write: the cluster's run, its records ranked by their fade draw (ties by lane), so the cull reads
                // only the head of the run the view's share keeps. A cell with no instance ranks past every one.
                // The chunk (WriteTileChunk) takes the largest axis scale of the cluster's records.
                if ( lane == 0u )
                    s_ClusterScale = 0u;
                barrier();
                s_Fade[lane] = placed ? r.Fade : 2.0;
                if ( placed )
                    atomicMax( s_ClusterScale, floatBitsToUint( RecordScale( r, p ) ) );
                barrier();
                if ( lane == 0u )
                {
                    WriteTileChunk( header, cluster, tile * kTileClusters +
                                                         gl_WorkGroupID.y * kTileClusterSide + gl_WorkGroupID.x, s_ClusterScale );
                    WriteTileNode( header, tile, s_ClusterScale );
                }
                if ( !placed )
                    return;
                uint rank = 0u;
                for ( uint j = 0u; j < 64u; ++j )
                {
                    float other = s_Fade[j];
                    if ( other < r.Fade || ( other == r.Fade && j < lane ) )
                        ++rank;
                }
                uint slot = TileWordsData[Base.z + cluster + 1u] + rank;
                if ( slot >= TileWordsData[Base.z + header + 1u] * kTilePageRecords )
                    return;
                // The cluster's root box Count wrote (the chunk's, WriteTileChunk): the record's root is stored
                // relative to it.
                vec3 lo, hi;
                for ( uint i = 0u; i < 3u; ++i )
                {
                    lo[i] = FromOrderedBits( TileWordsData[Base.z + cluster + 2u + i] );
                    hi[i] = FromOrderedBits( TileWordsData[Base.z + cluster + 5u + i] );
                }
                StoreRecord( TileRecordAt( header, slot ), r, lo, hi );
                return;
            }
        }
    }
}
