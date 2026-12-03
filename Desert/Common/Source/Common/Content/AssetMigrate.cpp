#include <Common/Content/AssetMigrate.hpp>

#include <Common/Content/AssetEnvelope.hpp>
#include <Common/Content/ExternalEntitiesFolder.hpp>
#include <Common/Content/ShaderAssetHeader.hpp>
#include <Common/Content/TextAssetHeader.hpp>
#include <Common/Core/AssetHandle.hpp>
#include <Common/Project/ProjectFormat.hpp>
#include <Common/Utilities/FileSystem.hpp>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <span>
#include <unordered_map>
#include <unordered_set>

namespace Common::Content
{
    namespace fs = std::filesystem;

    using Utils::FileSystem;

    namespace
    {
        struct GuidHash
        {
            std::size_t operator()( const AssetGuid& guid ) const noexcept
            {
                return std::hash<uint64_t>{}( guid.Hi ^ ( guid.Lo * 0x9E3779B97F4A7C15ull ) );
            }
        };

        // What one file states about itself, read once by the walk of its root.
        struct IndexRow
        {
            std::optional<AssetHeader> Header;
            std::string                HeaderError; // a format claims the file and its header is bad
        };

        // EVERY FILE UNDER ONE ROOT, by its root-relative key and by the GUID its header states. Built once per
        // root per call (source, target, engine): the GUID graph resolves through it without a registry singleton.
        // A GUID may be stated by more than one file (a mesh and the import record standing for it), so a GUID
        // names every file stating it and all of them travel together.
        struct ContentIndex
        {
            fs::path                        Root;
            std::map<std::string, IndexRow> ByKey; // ordered: a folder is a range
            std::unordered_map<AssetGuid, std::vector<std::string>, GuidHash> ByGuid;

            [[nodiscard]] const IndexRow* Find( const std::string& key ) const
            {
                const auto at = ByKey.find( key );
                return at == ByKey.end() ? nullptr : &at->second;
            }

            [[nodiscard]] const std::vector<std::string>* KeysOf( const AssetGuid& guid ) const
            {
                const auto at = ByGuid.find( guid );
                return at == ByGuid.end() ? nullptr : &at->second;
            }
        };

        // `assets:` / `engine:` - the mount tags from AssetHandle's one table, never spelled here.
        std::string MountPrefix( std::string_view tag )
        {
            return std::string( tag ) + ':';
        }

        fs::path NormalRoot( const fs::path& root )
        {
            if ( root.empty() )
                return root;
            std::error_code ec;
            fs::path        normal = fs::absolute( root, ec ).lexically_normal();
            if ( ec )
                normal = root.lexically_normal();
            if ( !normal.has_filename() )
                normal = normal.parent_path();
            return normal;
        }

        // A root-relative key with generic separators; empty for a spelling that leaves the root or is absolute.
        std::string NormalKey( std::string_view spelled )
        {
            const fs::path key = fs::path( std::string( spelled ) ).lexically_normal();
            if ( key.empty() || key.is_absolute() || key.has_root_name() )
                return {};
            std::string generic = key.generic_string();
            if ( generic == "." || generic.starts_with( "../" ) || generic == ".." )
                return {};
            return generic;
        }

        std::string KeyOf( const fs::path& file, const fs::path& root )
        {
            return NormalKey( file.lexically_normal().lexically_relative( root ).generic_string() );
        }

        bool IsGuidText( std::string_view text )
        {
            return text.size() == 32 &&
                   std::all_of( text.begin(), text.end(),
                                []( char c ) { return ( c >= '0' && c <= '9' ) || ( c >= 'a' && c <= 'f' ); } );
        }

        ContentIndex BuildIndex( const fs::path& root )
        {
            ContentIndex index;
            index.Root = root;
            if ( root.empty() )
                return index;
            // RECORD ONLY: this walk asks what a file states, not whether this build can load its body.
            const AssetHeaderReadContext context{ {}, true };
            for ( const fs::path& file : FileSystem::ListFilesRecursive( root ) )
            {
                // FileSystem's atomic writer leaves `<file>.tmp` behind a failed write: a second statement of the
                // file's GUID, never an asset of its own.
                if ( file.extension() == ".tmp" )
                    continue;
                std::string key = KeyOf( file, root );
                if ( key.empty() )
                    continue;
                IndexRow row;
                if ( auto stated = ReadAssetHeaderIfStated( file, context ); !stated )
                    row.HeaderError = stated.GetError();
                else
                    row.Header = stated.GetValue();
                if ( row.Header && !row.Header->Guid.IsNull() )
                    index.ByGuid[row.Header->Guid].push_back( key );
                index.ByKey.emplace( std::move( key ), std::move( row ) );
            }
            return index;
        }

        // A body whose string literals are read for `assets:` edges and rewritten: a text header or a shader
        // comment header, or a header-less JSON file (a scene's entity files, its descriptor index). A binary
        // envelope keeps its spelling; its GUID edges resolve first (AssetRegistry::FindByGuidReference).
        bool BodyIsText( std::string_view leading )
        {
            leading            = leading.substr( 0, std::min( leading.size(), ASSET_HEADER_SNIFF_BYTES ) );
            const auto sniffed = std::as_bytes( std::span<const char>( leading.data(), leading.size() ) );
            if ( TextHeaderFormat().Recognises( sniffed ) || ShaderCommentHeaderFormat().Recognises( sniffed ) )
                return true;
            for ( const char c : leading )
            {
                if ( std::isspace( static_cast<unsigned char>( c ) ) )
                    continue;
                return c == '{' || c == '[';
            }
            return false;
        }

        // One string literal of a text body and the innermost `{...}` it sits in (0 = none). The object is what
        // pairs a GUID with the path that locates it (`"MeshGuid"` beside `"MeshPath"`).
        struct BodyString
        {
            std::string_view Text;
            uint32_t         Object = 0;
        };

        // Every double-quoted literal of `body`. A literal never spans a line (JSON forbids a raw newline in a
        // string), so a stray quote in a shader comment costs at most the rest of its line.
        std::vector<BodyString> StringLiterals( std::string_view body )
        {
            std::vector<BodyString> strings;
            std::vector<uint32_t>   objects{ 0 };
            uint32_t                next = 1;
            for ( std::size_t i = 0; i < body.size(); ++i )
            {
                const char c = body[i];
                if ( c == '{' )
                {
                    objects.push_back( next++ );
                    continue;
                }
                if ( c == '}' )
                {
                    if ( objects.size() > 1 )
                        objects.pop_back();
                    continue;
                }
                if ( c != '"' )
                    continue;
                std::size_t end = i + 1;
                while ( end < body.size() && body[end] != '"' && body[end] != '\n' )
                    end += ( body[end] == '\\' && end + 1 < body.size() ) ? 2 : 1;
                if ( end >= body.size() || body[end] != '"' )
                {
                    i = end;
                    continue;
                }
                strings.push_back( { body.substr( i + 1, end - i - 1 ), objects.back() } );
                i = end;
            }
            return strings;
        }

        // The other literals of every object that holds `value`.
        std::vector<std::string_view> SiblingsOf( const std::vector<BodyString>& strings, std::string_view value )
        {
            std::vector<uint32_t> objects;
            for ( const BodyString& s : strings )
                if ( s.Text == value && s.Object != 0 &&
                     std::find( objects.begin(), objects.end(), s.Object ) == objects.end() )
                    objects.push_back( s.Object );
            std::vector<std::string_view> siblings;
            if ( objects.empty() )
                return siblings;
            for ( const BodyString& s : strings )
                if ( s.Text != value && std::find( objects.begin(), objects.end(), s.Object ) != objects.end() )
                    siblings.push_back( s.Text );
            return siblings;
        }

        enum class EdgeKind : uint8_t
        {
            Asset,   // Keys under the assets root the edge was resolved against
            Engine,  // under the engine root: never copied
            Missing, // nowhere
        };

        struct EdgeTarget
        {
            EdgeKind                 Kind = EdgeKind::Missing;
            std::vector<std::string> Keys;
        };

        struct Resolver
        {
            const ContentIndex& Assets;
            const ContentIndex& Engine;
            std::string         AssetsPrefix = MountPrefix( AssetHandle::AssetsTag() );
            std::string         EnginePrefix = MountPrefix( AssetHandle::EngineTag() );

            // A GUID edge: the assets root's GUID index, then the engine's; a GUID no header states (an engine
            // mesh without a header) is located by the path its referrer states beside it, the order
            // AssetRegistry::FindByGuidReference resolves in.
            EdgeTarget Guid( const AssetGuid& guid, const std::vector<BodyString>* body ) const
            {
                if ( const auto* keys = Assets.KeysOf( guid ) )
                    return { EdgeKind::Asset, *keys };
                if ( Engine.KeysOf( guid ) )
                    return { EdgeKind::Engine, {} };
                if ( body )
                    for ( const std::string_view sibling : SiblingsOf( *body, AssetGuidToText( guid ) ) )
                    {
                        if ( sibling.starts_with( EnginePrefix ) )
                            if ( const std::string key = NormalKey( sibling.substr( EnginePrefix.size() ) );
                                 !key.empty() && Engine.Find( key ) )
                                return { EdgeKind::Engine, {} };
                        if ( sibling.starts_with( AssetsPrefix ) )
                            if ( std::string key = NormalKey( sibling.substr( AssetsPrefix.size() ) );
                                 !key.empty() && Assets.Find( key ) )
                                return { EdgeKind::Asset, { std::move( key ) } };
                    }
                return {};
            }

            // A path edge `assets:<key>`: the file at the key; a key no file holds is a stale locator when a GUID
            // stated beside it resolves (the asset moved), and missing otherwise.
            EdgeTarget Path( const std::string& key, std::string_view spelled,
                             const std::vector<BodyString>& body ) const
            {
                if ( !key.empty() && Assets.Find( key ) )
                    return { EdgeKind::Asset, { key } };
                for ( const std::string_view sibling : SiblingsOf( body, spelled ) )
                {
                    if ( !IsGuidText( sibling ) )
                        continue;
                    const auto guid = AssetGuidFromText( sibling );
                    if ( !guid )
                        continue;
                    if ( const auto* keys = Assets.KeysOf( guid.GetValue() ) )
                        return { EdgeKind::Asset, *keys };
                    if ( Engine.KeysOf( guid.GetValue() ) )
                        return { EdgeKind::Engine, {} };
                }
                return {};
            }

            // An `engine:<key>` literal with no GUID beside it: an engine edge stated by path only. One with a GUID
            // beside it is that GUID's locator, and the header edge already answers for it.
            EdgeTarget EnginePath( std::string_view spelled ) const
            {
                const std::string key = NormalKey( spelled.substr( EnginePrefix.size() ) );
                if ( !key.empty() && Engine.Find( key ) )
                    return { EdgeKind::Engine, {} };
                return {};
            }

            static bool HasGuidBeside( std::string_view spelled, const std::vector<BodyString>& body )
            {
                const auto siblings = SiblingsOf( body, spelled );
                return std::any_of( siblings.begin(), siblings.end(), IsGuidText );
            }

            // Every edge one file states: its header's GUID dependencies, then (a text body) each distinct
            // `assets:` literal and each distinct GUID-less `engine:` literal. `visit( target, spelled, guid-or-null )`.
            template <class Visit>
            void ForEachEdge( const std::optional<AssetHeader>& header, const std::vector<BodyString>* body,
                              Visit&& visit ) const
            {
                if ( header )
                    for ( const AssetGuid& dependency : header->Dependencies )
                        visit( Guid( dependency, body ), AssetGuidToText( dependency ), &dependency );
                if ( !body )
                    return;
                std::unordered_set<std::string_view> seen;
                for ( const BodyString& s : *body )
                {
                    const bool assets = s.Text.starts_with( AssetsPrefix );
                    if ( ( !assets && !s.Text.starts_with( EnginePrefix ) ) || !seen.insert( s.Text ).second )
                        continue;
                    if ( assets )
                        visit( Path( NormalKey( s.Text.substr( AssetsPrefix.size() ) ), s.Text, *body ),
                               std::string( s.Text ), static_cast<const AssetGuid*>( nullptr ) );
                    else if ( !HasGuidBeside( s.Text, *body ) )
                        visit( EnginePath( s.Text ), std::string( s.Text ),
                               static_cast<const AssetGuid*>( nullptr ) );
                }
            }
        };

        // A text referrer's `assets:<Key>` becomes `assets:<TargetKey>` for every Rewrite row. The whole quoted
        // literal is matched, so `Grass.delayerinfo` never rewrites inside `FieldGrass.delayerinfo`.
        std::string ApplySpellings( std::string text, const std::map<std::string, std::string>& spellings )
        {
            if ( spellings.empty() )
                return text;
            const std::string prefix = MountPrefix( AssetHandle::AssetsTag() );
            for ( const auto& [from, to] : spellings )
            {
                const std::string needle      = '"' + prefix + from + '"';
                const std::string replacement = '"' + prefix + to + '"';
                for ( std::size_t at = text.find( needle ); at != std::string::npos;
                      at             = text.find( needle, at + replacement.size() ) )
                    text.replace( at, needle.size(), replacement );
            }
            return text;
        }

        bool SameBytesOnDisk( const fs::path& a, const fs::path& b )
        {
            std::error_code ea;
            std::error_code eb;
            const auto      sizeA = fs::file_size( a, ea );
            const auto      sizeB = fs::file_size( b, eb );
            if ( ea || eb || sizeA != sizeB )
                return false;
            std::ifstream inA( a, std::ios::binary );
            std::ifstream inB( b, std::ios::binary );
            if ( !inA || !inB )
                return false;
            constexpr std::size_t chunk = 1 << 16;
            std::vector<char>     bufA( chunk );
            std::vector<char>     bufB( chunk );
            for ( ;; )
            {
                inA.read( bufA.data(), static_cast<std::streamsize>( chunk ) );
                inB.read( bufB.data(), static_cast<std::streamsize>( chunk ) );
                const auto got = inA.gcount();
                if ( got != inB.gcount() ||
                     std::memcmp( bufA.data(), bufB.data(), static_cast<std::size_t>( got ) ) != 0 )
                    return false;
                if ( got < static_cast<std::streamsize>( chunk ) )
                    return true;
            }
        }

        std::string GuidWords( const std::optional<AssetHeader>& header )
        {
            return header && !header->Guid.IsNull() ? "GUID " + AssetGuidToText( header->Guid ) : "no GUID";
        }

        // What the walk read of one planned row, parallel to MigrationPlan::Files.
        struct WalkedRow
        {
            std::optional<AssetHeader> Header;
            bool                       Text = false;
            std::string                Body; // a text row's source bytes
        };

        PlannedFile RefusedRow( std::string key, const AssetGuid& guid, MigrationRefusal refusal,
                                std::string reason )
        {
            PlannedFile row;
            row.Key       = key;
            row.TargetKey = std::move( key );
            row.Guid      = guid;
            row.Action    = MigrationAction::Refuse;
            row.Refusal   = refusal;
            row.Reason    = std::move( reason );
            return row;
        }

        // Classifies every non-refused row against the target (MigrationAction). Rewrite spellings first, to a
        // fixed point (a rewritten referrer's bytes match its own target copy only once its edges are spelled
        // as the target spells them); then every comparison is made against the bytes the plan writes.
        void ClassifyAgainstTarget( MigrationPlan& plan, const std::vector<WalkedRow>& walked,
                                    const fs::path& source, const fs::path& target )
        {
            const ContentIndex                 targetIndex = BuildIndex( target );
            std::map<std::string, std::string> spellings;

            const auto planned = [&]( std::size_t i ) { return ApplySpellings( walked[i].Body, spellings ); };
            const auto equals  = [&]( std::size_t i, const std::string& targetKey )
            {
                const fs::path there = target / targetKey;
                if ( !walked[i].Text )
                    return SameBytesOnDisk( source / plan.Files[i].Key, there );
                const auto bytes = FileSystem::ReadFileContent( there );
                return bytes.IsSuccess() && bytes.GetValue() == planned( i );
            };
            const auto sameGuidAtKey = [&]( const PlannedFile& row )
            {
                const IndexRow* atKey = targetIndex.Find( row.Key );
                return atKey && atKey->Header && atKey->Header->Guid == row.Guid;
            };
            // Two files may state one GUID (a mesh and its import record): a target key that is another planned
            // row of the same GUID is that row's own place, not this row's GUID living elsewhere.
            std::unordered_set<std::string> plannedKeys;
            for ( const PlannedFile& row : plan.Files )
                if ( !row.Guid.IsNull() )
                    plannedKeys.insert( row.Key );
            const auto elsewhere = [&]( const PlannedFile& row )
            {
                std::vector<std::string> keys;
                if ( row.Guid.IsNull() || sameGuidAtKey( row ) )
                    return keys;
                if ( const auto* stated = targetIndex.KeysOf( row.Guid ) )
                    for ( const std::string& key : *stated )
                        if ( key != row.Key && !plannedKeys.contains( key ) )
                            keys.push_back( key );
                return keys;
            };

            for ( bool grew = true; grew; )
            {
                grew = false;
                for ( std::size_t i = 0; i < plan.Files.size(); ++i )
                {
                    const PlannedFile& row = plan.Files[i];
                    if ( row.Action == MigrationAction::Refuse || spellings.contains( row.Key ) )
                        continue;
                    for ( const std::string& key : elsewhere( row ) )
                        if ( equals( i, key ) )
                        {
                            spellings.emplace( row.Key, key );
                            grew = true;
                            break;
                        }
                }
            }

            for ( std::size_t i = 0; i < plan.Files.size(); ++i )
            {
                PlannedFile& row = plan.Files[i];
                if ( row.Action == MigrationAction::Refuse )
                    continue;
                const fs::path from = source / row.Key;
                if ( walked[i].Text )
                    row.Bytes = planned( i ).size();
                if ( const auto spelled = spellings.find( row.Key ); spelled != spellings.end() )
                {
                    if ( equals( i, spelled->second ) )
                    {
                        row.Action    = MigrationAction::Rewrite;
                        row.TargetKey = spelled->second;
                        continue;
                    }
                    row.Action  = MigrationAction::Refuse;
                    row.Refusal = MigrationRefusal::SameGuidOtherContent;
                    row.Reason  = "'" + from.string() + "' and '" + ( target / spelled->second ).string() +
                                 "' state GUID " + AssetGuidToText( row.Guid ) + " with different bytes";
                    continue;
                }
                if ( const IndexRow* atKey = targetIndex.Find( row.Key ) )
                {
                    if ( equals( i, row.Key ) )
                    {
                        row.Action = MigrationAction::Identical;
                        continue;
                    }
                    row.Action  = MigrationAction::Refuse;
                    row.Refusal = sameGuidAtKey( row ) ? MigrationRefusal::SameGuidOtherContent
                                                       : MigrationRefusal::KeyTakenByOtherGuid;
                    row.Reason  = row.Refusal == MigrationRefusal::SameGuidOtherContent
                                       ? "'" + from.string() + "' and '" + ( target / row.Key ).string() +
                                             "' state " + GuidWords( walked[i].Header ) + " with different bytes"
                                       : "'" + ( target / row.Key ).string() + "' exists and states " +
                                             GuidWords( atKey->Header ) + "; '" + from.string() + "' states " +
                                             GuidWords( walked[i].Header );
                    continue;
                }
                if ( const auto keys = elsewhere( row ); !keys.empty() )
                {
                    row.Action  = MigrationAction::Refuse;
                    row.Refusal = MigrationRefusal::SameGuidOtherContent;
                    row.Reason  = "'" + from.string() + "' and '" + ( target / keys.front() ).string() +
                                 "' state GUID " + AssetGuidToText( row.Guid ) + " with different bytes";
                    continue;
                }
                row.Action = MigrationAction::Copy;
            }
        }
    } // namespace

    bool MigrationPlan::Refused() const
    {
        return std::any_of( Files.begin(), Files.end(),
                            []( const PlannedFile& row ) { return row.Action == MigrationAction::Refuse; } );
    }

    ResultStr<MigrationPlan> PlanMigration( const MigrationRoots& roots, std::string_view rootKey )
    {
        using Out = MigrationPlan;
        std::error_code ec;
        if ( roots.SourceAssets.empty() || !fs::is_directory( roots.SourceAssets, ec ) )
            return MakeError<Out>( "migrate: the source assets root '" + roots.SourceAssets.string() +
                                   "' is no folder" );
        if ( !roots.TargetAssets.empty() )
        {
            if ( !fs::is_directory( roots.TargetAssets, ec ) )
                return MakeError<Out>( "migrate: the target assets root '" + roots.TargetAssets.string() +
                                       "' is no folder" );
            if ( fs::equivalent( roots.SourceAssets, roots.TargetAssets, ec ) )
                return MakeError<Out>( "migrate: source and target are one assets root ('" +
                                       roots.SourceAssets.string() + "'); migrate copies into ANOTHER project" );
        }
        const fs::path    source       = NormalRoot( roots.SourceAssets );
        const fs::path    target       = NormalRoot( roots.TargetAssets );
        const std::string assetsPrefix = MountPrefix( AssetHandle::AssetsTag() );
        std::string_view  spelledRoot  = rootKey;
        if ( spelledRoot.starts_with( assetsPrefix ) )
            spelledRoot.remove_prefix( assetsPrefix.size() );
        const std::string key = NormalKey( spelledRoot );

        // EVERY KEY THE WALK QUEUES IS A ROW OF THIS INDEX: the root is checked against it here, an edge resolves
        // through it, a companion folder is a range of it. A file the index skips (a `.tmp` working file) is no
        // root either.
        const ContentIndex sourceIndex = BuildIndex( source );
        if ( key.empty() || !sourceIndex.Find( key ) )
            return MakeError<Out>( "migrate: '" + std::string( rootKey ) + "' is no asset file under '" +
                                   source.string() + "'" );

        MigrationPlan plan;
        plan.Roots   = roots;
        plan.RootKey = key;

        const ContentIndex engineIndex = BuildIndex( NormalRoot( roots.EngineRoot ) );
        const Resolver     resolver{ sourceIndex, engineIndex };

        std::vector<WalkedRow>          walked;
        std::deque<std::string>         queue{ key };
        std::unordered_set<std::string> queued{ key };
        std::unordered_set<std::string> missingSeen;
        std::unordered_set<std::string> engineSeen;
        const auto                      enqueue = [&]( const std::string& next )
        {
            if ( queued.insert( next ).second )
                queue.push_back( next );
        };

        while ( !queue.empty() )
        {
            const std::string current = std::move( queue.front() );
            queue.pop_front();
            const fs::path file = source / current;

            const IndexRow* indexed = sourceIndex.Find( current ); // non-null: see the index above
            if ( !indexed->HeaderError.empty() )
            {
                plan.Files.push_back(
                     RefusedRow( current, {}, MigrationRefusal::HeaderUnreadable, indexed->HeaderError ) );
                walked.emplace_back();
                continue;
            }

            const auto leading = FileSystem::ReadFileContentPrefix( file, ASSET_HEADER_SNIFF_BYTES );
            if ( !leading )
            {
                plan.Files.push_back( RefusedRow( current, {}, MigrationRefusal::HeaderUnreadable,
                                                  "cannot read '" + file.string() + "': " + leading.GetError() ) );
                walked.emplace_back();
                continue;
            }

            WalkedRow walk;
            walk.Header = indexed->Header;
            walk.Text   = BodyIsText( leading.GetValue() );
            if ( walk.Text )
            {
                auto body = FileSystem::ReadFileContent( file );
                if ( !body )
                {
                    plan.Files.push_back(
                         RefusedRow( current, {}, MigrationRefusal::HeaderUnreadable,
                                     "cannot read '" + file.string() + "': " + body.GetError() ) );
                    walked.emplace_back();
                    continue;
                }
                walk.Body = body.ExtractValue();
            }

            std::error_code sizeEc;
            const auto      size = fs::file_size( file, sizeEc );
            PlannedFile     row;
            row.Key       = current;
            row.TargetKey = current;
            row.Guid      = walk.Header ? walk.Header->Guid : AssetGuid{};
            row.Bytes     = sizeEc ? 0 : static_cast<uint64_t>( size );
            plan.Files.push_back( std::move( row ) );
            // The row's place is taken now (the closure is listed in walk order); its walk data lands there after
            // the edges, whose missing rows follow it. The literals are views into `walk.Body`, which stays put.
            walked.emplace_back();
            const std::size_t at = walked.size() - 1;

            const std::vector<BodyString> strings = walk.Text ? StringLiterals( walk.Body ) : std::vector<BodyString>{};
            resolver.ForEachEdge(
                 walk.Header, walk.Text ? &strings : nullptr,
                 [&]( const EdgeTarget& edge, const std::string& spelled, const AssetGuid* guid )
                 {
                     if ( edge.Kind == EdgeKind::Asset )
                         for ( const std::string& next : edge.Keys )
                             enqueue( next );
                     else if ( edge.Kind == EdgeKind::Engine )
                     {
                         if ( engineSeen.insert( spelled ).second )
                             ++plan.EngineEdges;
                     }
                     else if ( missingSeen.insert( spelled ).second )
                     {
                         const std::string missingKey =
                              spelled.starts_with( assetsPrefix ) ? spelled.substr( assetsPrefix.size() ) : spelled;
                         plan.Files.push_back( RefusedRow(
                              missingKey, guid ? *guid : AssetGuid{}, MigrationRefusal::UnresolvedDependency,
                              "'" + file.string() + "' names " + spelled + ", which is no file under '" +
                                   source.string() + "' and nothing under the engine root '" +
                                   roots.EngineRoot.string() + "'" ) );
                         walked.emplace_back();
                     }
                 } );
            const bool scene = walk.Header && walk.Header->Kind == ContentKind::Scene;
            walked[at]       = std::move( walk );

            // A scene takes its companion folders (entity files, built HLODs): they are named by its path, not by
            // an edge, and the scene loads without them with every entity missing.
            if ( scene )
                for ( const fs::path& folder : SceneCompanionDirectoriesOf( file ) )
                {
                    const std::string prefix = KeyOf( folder, source ) + "/";
                    for ( auto it = sourceIndex.ByKey.lower_bound( prefix );
                          it != sourceIndex.ByKey.end() && it->first.starts_with( prefix ); ++it )
                        enqueue( it->first );
                }
        }

        if ( !target.empty() )
            ClassifyAgainstTarget( plan, walked, source, target );
        return MakeSuccess( std::move( plan ) );
    }

    ResultStr<MigrationReport> ExecuteMigration( const MigrationPlan& plan )
    {
        using Out = MigrationReport;
        if ( plan.Refused() )
        {
            const auto first = std::find_if( plan.Files.begin(), plan.Files.end(), []( const PlannedFile& row )
                                             { return row.Action == MigrationAction::Refuse; } );
            return MakeError<Out>( "migrate '" + plan.RootKey + "' refused: " + first->Key + ": " +
                                   first->Reason );
        }
        std::error_code ec;
        if ( plan.Roots.TargetAssets.empty() || !fs::is_directory( plan.Roots.TargetAssets, ec ) )
            return MakeError<Out>( "migrate '" + plan.RootKey + "': the plan has no target assets root ('" +
                                   plan.Roots.TargetAssets.string() + "')" );

        const fs::path source = NormalRoot( plan.Roots.SourceAssets );
        const fs::path target = NormalRoot( plan.Roots.TargetAssets );

        std::map<std::string, std::string> spellings;
        for ( const PlannedFile& row : plan.Files )
            if ( row.Action == MigrationAction::Rewrite )
                spellings.emplace( row.Key, row.TargetKey );

        // The target is checked again, not trusted from the plan: a file that appeared since would be overwritten.
        for ( const PlannedFile& row : plan.Files )
            if ( row.Action == MigrationAction::Copy && fs::exists( target / row.TargetKey, ec ) )
                return MakeError<Out>( "migrate '" + plan.RootKey + "': '" + ( target / row.TargetKey ).string() +
                                       "' appeared in the target after the plan was made; plan again" );

        MigrationReport report;
        report.RootKey = plan.RootKey;
        report.Closure = static_cast<uint32_t>( plan.Files.size() );

        // ALL OR NOTHING: every file written and every folder created so far, removed in reverse on a failure.
        std::vector<fs::path> written;
        std::vector<fs::path> createdFolders;
        const auto            rollback = [&]( const std::string& why )
        {
            std::error_code removeEc;
            for ( auto it = written.rbegin(); it != written.rend(); ++it )
                fs::remove( *it, removeEc );
            for ( auto it = createdFolders.rbegin(); it != createdFolders.rend(); ++it )
                fs::remove( *it, removeEc );
            return MakeError<Out>( "migrate '" + plan.RootKey + "': " + why + "; the " +
                                   std::to_string( written.size() ) + " file(s) written before it were removed" );
        };

        for ( const PlannedFile& row : plan.Files )
        {
            if ( row.Action != MigrationAction::Copy )
                continue;
            const fs::path from  = source / row.Key;
            const fs::path to    = target / row.TargetKey;
            auto           bytes = FileSystem::ReadFileContent( from );
            if ( !bytes )
                return rollback( "cannot read '" + from.string() + "': " + bytes.GetError() );
            std::string content = bytes.ExtractValue();
            if ( BodyIsText( content ) )
                content = ApplySpellings( std::move( content ), spellings );

            std::vector<fs::path> missingFolders;
            std::error_code       folderEc;
            for ( fs::path folder = to.parent_path(); !folder.empty() && !fs::exists( folder, folderEc );
                  folder          = folder.parent_path() )
                missingFolders.push_back( folder );
            if ( !missingFolders.empty() )
                fs::create_directories( to.parent_path(), folderEc );
            // Recorded before the check: a creation that failed half-way leaves its upper folders, and the
            // rollback removes them (a folder that was never made is simply not there to remove).
            createdFolders.insert( createdFolders.end(), missingFolders.rbegin(), missingFolders.rend() );
            if ( folderEc )
                return rollback( "cannot create '" + to.parent_path().string() + "': " + folderEc.message() );

            if ( const auto wrote = FileSystem::WriteBytesToFileAtomic(
                      to, std::as_bytes( std::span<const char>( content.data(), content.size() ) ) );
                 !wrote )
                return rollback( "cannot write '" + to.string() + "': " + wrote.GetError() );
            written.push_back( to );
            ++report.Written;
            report.Bytes += content.size();
        }

        // THE TARGET, READ BACK: every migrated file states its source GUID, and every edge it states resolves
        // under the target assets root or the engine root.
        const ContentIndex targetIndex = BuildIndex( target );
        const ContentIndex engineIndex = BuildIndex( NormalRoot( plan.Roots.EngineRoot ) );
        const Resolver     resolver{ targetIndex, engineIndex };
        for ( const PlannedFile& row : plan.Files )
        {
            if ( row.Action == MigrationAction::Identical )
                ++report.Identical;
            else if ( row.Action == MigrationAction::Rewrite )
                ++report.Rewritten;
            const IndexRow* there = targetIndex.Find( row.TargetKey );
            if ( !there )
            {
                ++report.Missing;
                continue;
            }
            if ( !row.Guid.IsNull() && ( !there->Header || there->Header->Guid != row.Guid ) )
                ++report.GuidMismatch;
            std::string body;
            if ( const auto leading =
                      FileSystem::ReadFileContentPrefix( target / row.TargetKey, ASSET_HEADER_SNIFF_BYTES );
                 leading && BodyIsText( leading.GetValue() ) )
            {
                auto read = FileSystem::ReadFileContent( target / row.TargetKey );
                if ( !read )
                {
                    ++report.Missing;
                    continue;
                }
                body = read.ExtractValue();
            }
            const std::vector<BodyString> strings =
                 body.empty() ? std::vector<BodyString>{} : StringLiterals( body );
            resolver.ForEachEdge( there->Header, body.empty() ? nullptr : &strings,
                                  [&]( const EdgeTarget& edge, const std::string&, const AssetGuid* )
                                  {
                                      if ( edge.Kind == EdgeKind::Missing )
                                          ++report.Missing;
                                  } );
        }
        return MakeSuccess( std::move( report ) );
    }

    MigrationReport ReportRefusedPlan( const MigrationPlan& plan )
    {
        MigrationReport report;
        report.RootKey = plan.RootKey;
        report.Closure = static_cast<uint32_t>( plan.Files.size() );
        for ( const PlannedFile& row : plan.Files )
        {
            if ( row.Action == MigrationAction::Identical )
                ++report.Identical;
            else if ( row.Action == MigrationAction::Rewrite )
                ++report.Rewritten;
            else if ( row.Action == MigrationAction::Refuse )
            {
                if ( row.Refusal == MigrationRefusal::UnresolvedDependency )
                    ++report.Missing;
                report.Refusals.push_back( row.Key + ": " + row.Reason );
            }
        }
        return report;
    }

    std::string FormatMigrationReportLine( const MigrationReport& report )
    {
        std::string line =
             std::string( kMigrationLogTag ) + " root=" + report.RootKey +
             " closure=" + std::to_string( report.Closure ) + " written=" + std::to_string( report.Written ) +
             " identical=" + std::to_string( report.Identical ) +
             " rewritten=" + std::to_string( report.Rewritten ) + " missing=" + std::to_string( report.Missing ) +
             " guid-mismatch=" + std::to_string( report.GuidMismatch ) +
             " bytes=" + std::to_string( report.Bytes );
        if ( !report.Refusals.empty() )
            line += " refused=" + std::to_string( report.Refusals.size() ) + " first=" + report.Refusals.front();
        return line;
    }

    ResultStr<fs::path> AssetsRootOfProject( const fs::path& deproj )
    {
        using Out       = fs::path;
        const auto json = FileSystem::ReadFileContent( deproj );
        if ( !json )
            return MakeError<Out>( "cannot read the project '" + deproj.string() + "': " + json.GetError() );
        const auto project = Common::Project::ReadProjectFile( json.GetValue() );
        if ( !project )
            return MakeError<Out>( "'" + deproj.string() + "' is not a readable project: " + project.GetError() );
        const fs::path  root = ( deproj.parent_path() / project.GetValue().AssetsRoot ).lexically_normal();
        std::error_code ec;
        if ( !fs::is_directory( root, ec ) )
            return MakeError<Out>( "AssetsRoot \"" + project.GetValue().AssetsRoot + "\" of '" + deproj.string() +
                                   "' resolves to '" + root.string() + "', which is no folder" );
        return MakeSuccess( fs::path( root ) );
    }
} // namespace Common::Content
