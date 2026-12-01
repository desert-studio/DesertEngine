#include "ReflectionSerializer.hpp"

#include <Common/Content/AssetEnvelope.hpp>
#include <Common/Content/TextAssetHeader.hpp>
#include <Common/Core/Logger.hpp>
#include <Engine/Reflection/FieldValue.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <vector>
#include <glm/glm.hpp>


namespace Desert::Reflection
{
    namespace
    {
        // The asset types a reflected field stores as {"Guid", "Path"}: skyboxes since SCNE 29, textures
        // (the UI sprites and the splash) since SCNE 30, the level's Default Pawn prefab since SCNE 40, the Audio
        // Source's sound since SCNE 42, static meshes and materials since asset-reference format v1 (AREF,
        // STATICMESH-FORMAT: the Static Mesh's MeshHandle / MaterialSlots and every Asset<MaterialAsset> field), a
        // water body's wave set (WaterBodyData::WaterWaves) as its material beside it, a local light's IES
        // profile (Point/Spot/RectLightData::IesProfile, LIGHTS-RECT-IES) from its first version.
        // Every other type still stores its key alone.
        bool IsStoredByGuid( const std::string& assetType )
        {
            return assetType == "SkyboxAsset" || assetType == "TextureAsset" || assetType == "PrefabAsset" ||
                   assetType == "FoliageTypeAsset" || assetType == "SoundAsset" || assetType == "StaticMeshAsset" ||
                   assetType == "MaterialAsset" || assetType == "WaterWavesAsset" || assetType == "WaterLiquidAsset" ||
                   assetType == "IesProfileAsset" || assetType == "SparseVolumeAsset";
        }

        void WriteVec( Common::Json::Object& out, const std::string& name, const float* v, int count )
        {
            Common::Json::Value::Array arr;
            for ( int i = 0; i < count; ++i )
                arr.emplace_back( static_cast<double>( v[i] ) );
            out[name] = std::move( arr );
        }

        // Enums can have any integral underlying type (enum class : uint8_t, etc.). Read/write exactly
        // `size` bytes so we never touch adjacent fields.
        int64_t ReadIntBySize( const void* p, std::size_t size )
        {
            switch ( size )
            {
                case 1:
                    return *static_cast<const int8_t*>( p );
                case 2:
                    return *static_cast<const int16_t*>( p );
                case 8:
                    return *static_cast<const int64_t*>( p );
                default:
                    return *static_cast<const int32_t*>( p );
            }
        }

        // An enum's stored integer fits the field when ReadIntBySize could have produced it.
        bool FitsIntBySize( std::size_t size, int64_t value )
        {
            switch ( size )
            {
                case 1:
                    return value >= INT8_MIN && value <= INT8_MAX;
                case 2:
                    return value >= INT16_MIN && value <= INT16_MAX;
                case 8:
                    return true;
                default:
                    return value >= INT32_MIN && value <= INT32_MAX;
            }
        }

        void WriteIntBySize( void* p, std::size_t size, int64_t value )
        {
            switch ( size )
            {
                case 1:
                    *static_cast<int8_t*>( p ) = static_cast<int8_t>( value );
                    break;
                case 2:
                    *static_cast<int16_t*>( p ) = static_cast<int16_t>( value );
                    break;
                case 8:
                    *static_cast<int64_t*>( p ) = value;
                    break;
                default:
                    *static_cast<int32_t*>( p ) = static_cast<int32_t>( value );
                    break;
            }
        }
    } // namespace

    namespace
    {
        // Whether an object of @p type holds an asset reference anywhere inside it: a handle, a vector of
        // handles, a nested struct or a vector of structs that does. Only such a vector of structs takes the
        // per-element reference form below; a handle-free one keeps the JSON lambda's form, byte for byte.
        // The walk keeps a visited list: a struct may hold a vector of itself (a tree's children).
        [[nodiscard]] bool HoldsReferences( const TypeInfo& root )
        {
            std::vector<const TypeInfo*> visited{ &root };
            std::vector<const TypeInfo*> stack{ &root };
            auto push = [&]( const TypeInfo* t )
            {
                if ( t != nullptr && std::find( visited.begin(), visited.end(), t ) == visited.end() )
                {
                    visited.push_back( t );
                    stack.push_back( t );
                }
            };
            while ( !stack.empty() )
            {
                const TypeInfo* type = stack.back();
                stack.pop_back();
                for ( const FieldInfo& field : type->Fields )
                {
                    if ( field.Type == FieldType::AssetHandle || field.ContainerHandles )
                        return true;
                    if ( field.IsContainer )
                        push( field.ElementStruct );
                    else if ( field.Type == FieldType::Struct )
                        push( field.StructType );
                }
            }
            return false;
        }

        // A vector of a reflected struct that holds references, under a resolver: written element by element
        // through SerializeReflected, so a handle inside an element takes the reference form a single handle
        // field takes ({Guid,Path} / the stable key) instead of the raw id the JSON lambda writes.
        [[nodiscard]] bool ElementsTakeReferenceForm( const FieldInfo& field, const AssetResolver* resolver )
        {
            return resolver != nullptr && field.IsContainer && field.ElementStruct != nullptr &&
                   field.ContainerSize != nullptr && field.ContainerResize != nullptr &&
                   field.ContainerElementAt != nullptr && field.ContainerElementMut != nullptr &&
                   HoldsReferences( *field.ElementStruct );
        }

        // Writes one field that is not a nested struct (SerializeReflected walks those).
        void WriteField( Common::Json::Object& out, const FieldInfo& field, const void* p,
                         const AssetResolver* resolver )
        {
            // A vector of asset handles under a resolver: each element in the SAME reference form a single
            // handle of that asset type is written in (the element is written as a one-handle field).
            if ( field.IsContainer && field.ContainerHandles && resolver != nullptr )
            {
                FieldInfo element   = field;
                element.IsContainer = false;
                element.Type        = FieldType::AssetHandle;
                element.Name        = "Element";
                Common::Json::Value::Array array;
                for ( const uint64_t handle : field.ContainerHandles( p ) )
                {
                    Common::Json::Object one;
                    WriteField( one, element, &handle, resolver );
                    array.push_back( std::move( one["Element"] ) );
                }
                out[field.Name] = Common::Json::Value( std::move( array ) );
                return;
            }
            if ( ElementsTakeReferenceForm( field, resolver ) )
            {
                Common::Json::Value::Array array;
                const std::size_t          count = field.ContainerSize( p );
                for ( std::size_t i = 0; i < count; ++i )
                    array.push_back( Common::Json::Value(
                         SerializeReflected( *field.ElementStruct, field.ContainerElementAt( p, i ), resolver ) ) );
                out[field.Name] = Common::Json::Value( std::move( array ) );
                return;
            }
            // Containers route through the codegen-emitted typed lambda (the switch can't iterate vectors).
            if ( field.IsContainer && field.SerializeContainer )
            {
                out[field.Name] = field.SerializeContainer( p );
                return;
            }

            switch ( field.Type )
            {
                case FieldType::Bool:
                    out[field.Name] = *static_cast<const bool*>( p );
                    break;
                case FieldType::Int:
                    out[field.Name] = static_cast<int64_t>( *static_cast<const int32_t*>( p ) );
                    break;
                case FieldType::UInt:
                    out[field.Name] = static_cast<int64_t>( *static_cast<const uint32_t*>( p ) );
                    break;
                case FieldType::Float:
                    out[field.Name] = static_cast<double>( *static_cast<const float*>( p ) );
                    break;
                case FieldType::Double:
                    out[field.Name] = *static_cast<const double*>( p );
                    break;
                case FieldType::String:
                    out[field.Name] = *static_cast<const std::string*>( p );
                    break;
                case FieldType::Vec2:
                    WriteVec( out, field.Name, static_cast<const float*>( p ), 2 );
                    break;
                case FieldType::Vec3:
                    WriteVec( out, field.Name, static_cast<const float*>( p ), 3 );
                    break;
                case FieldType::Vec4:
                    WriteVec( out, field.Name, static_cast<const float*>( p ), 4 );
                    break;
                case FieldType::Enum:
                    out[field.Name] = ReadIntBySize( p, field.Size );
                    break;
                case FieldType::AssetHandle:
                    if ( resolver != nullptr && IsStoredByGuid( field.Meta.AssetType ) )
                    {
                        // SCNE 29 (skybox) / 30 (texture): the GUID is the identity, the key only locates it.
                        const uint64_t       handle = *static_cast<const uint64_t*>( p );
                        Common::Json::Object ref;
                        ref["Guid"]     = resolver->ToGuid( handle, field.Meta.AssetType );
                        ref["Path"]     = resolver->ToPath( handle, field.Meta.AssetType );
                        out[field.Name] = Common::Json::Value( std::move( ref ) );
                    }
                    else if ( resolver != nullptr && resolver->ToPath )
                        out[field.Name] =
                             resolver->ToPath( *static_cast<const uint64_t*>( p ), field.Meta.AssetType );
                    else
                        out[field.Name] = static_cast<int64_t>( *static_cast<const uint64_t*>( p ) );
                    break;
                case FieldType::Struct: // nested structs are walked by SerializeReflected's own stack
                default:
                    break;
            }
        }
    } // namespace

    Common::Json::Object SerializeReflected( const TypeInfo& type, const void* obj, const AssetResolver* resolver )
    {
        // Reflected structs nest (a Struct field names another TypeInfo), so the walk keeps its own stack
        // rather than recursing: one frame per struct being written. A finished nested struct goes into its
        // parent under its field name the moment it completes — the key order a recursive writer produces.
        struct Frame
        {
            const TypeInfo*      Type;
            const std::byte*     Base;
            const FieldInfo*     Field; // the parent's field this struct is written under; null at the root
            std::size_t          Next;
            Common::Json::Object Out;
        };
        std::vector<Frame> stack;
        stack.push_back( { &type, static_cast<const std::byte*>( obj ), nullptr, 0, {} } );
        while ( true )
        {
            Frame& top = stack.back();
            if ( top.Next == top.Type->Fields.size() )
            {
                if ( stack.size() == 1 )
                    return std::move( top.Out );
                Common::Json::Object done  = std::move( top.Out );
                const FieldInfo*     field = top.Field;
                stack.pop_back();
                stack.back().Out[field->Name] = Common::Json::Value( std::move( done ) );
                continue;
            }
            const FieldInfo& field = top.Type->Fields[top.Next++];
            const void*      p     = top.Base + field.Offset;
            // A container goes through its typed lambda (WriteField) whatever its element type.
            if ( field.Type == FieldType::Struct && !( field.IsContainer && field.SerializeContainer ) )
            {
                if ( field.StructType != nullptr )
                    stack.push_back( { field.StructType, static_cast<const std::byte*>( p ), &field, 0, {} } );
                continue;
            }
            WriteField( top.Out, field, p, resolver );
        }
    }

    uint64_t ResolveGuidRef( const AssetResolver& resolver, const std::string& text, const std::string& path,
                             const char* type, const std::string& what )
    {
        if ( text.empty() )
        {
            if ( !path.empty() )
                LOG_ERROR( "[ComponentRegistry] {0} states no GUID but a path '{1}' - the path is a locator, "
                           "not an identity, so the reference stays empty",
                           what, path );
            return 0;
        }
        const auto guid = Common::Content::AssetGuidFromText( text );
        if ( !guid )
        {
            LOG_ERROR( "[ComponentRegistry] {0} states '{1}', which is not a GUID ({2}) - the reference stays "
                       "empty",
                       what, text, guid.GetError() );
            return 0;
        }
        if ( guid.GetValue().IsNull() )
        {
            LOG_ERROR( "[ComponentRegistry] {0} states the null GUID - the reference stays empty", what );
            return 0;
        }
        const uint64_t expected = static_cast<uint64_t>( Common::Content::HandleForGuid( guid.GetValue() ) );
        if ( const uint64_t known = resolver.FromGuid( expected, type ); known != 0 )
            return known;
        const uint64_t located = path.empty() ? 0 : resolver.FromPath( path, type );
        if ( located == expected )
            return located;
        LOG_ERROR( "[ComponentRegistry] {0} names GUID {1}, but its locator '{2}' {3} - the reference stays "
                   "empty",
                   what, text, path,
                   located == 0 ? std::format( "loads no {}", type )
                                : std::format( "holds a different asset (handle {})", located ) );
        return 0;
    }

    namespace
    {
        // Reads one field that is not a nested struct (DeserializeReflected walks those).
        void ReadField( const FieldInfo& field, void* p, const Common::Json::Node& g, Common::Json::Issues& issues,
                        const AssetResolver* resolver )
        {
            using Common::Json::Kind;
            // The reader of the writer's handle-vector form above. A vector is ONE field (ReadContainer's
            // rule): an element that does not resolve cleanly leaves the whole vector as it was.
            if ( field.IsContainer && field.AssignHandles && resolver != nullptr )
            {
                if ( !g.ExpectKind( Kind::Array, issues ) )
                    return;
                FieldInfo element   = field;
                element.IsContainer = false;
                element.Type        = FieldType::AssetHandle;
                std::vector<uint64_t> read;
                const std::size_t     before = issues.size();
                g.ForEachElement(
                     [&]( std::size_t, const Common::Json::Node& node )
                     {
                         uint64_t handle = 0;
                         ReadField( element, &handle, node, issues, resolver );
                         read.push_back( handle );
                     } );
                if ( issues.size() == before )
                    field.AssignHandles( p, read );
                return;
            }
            // The reader of the per-element form above. Every element is rebuilt from the struct's defaults (a
            // field an element does not state is the default, never a value left over from the old vector) and
            // read under the field rule of a nested struct. A raw id inside an element - the JSON lambda's form,
            // what a file written before this reader holds - takes ReadField's raw-handle route.
            if ( ElementsTakeReferenceForm( field, resolver ) )
            {
                if ( !g.ExpectKind( Kind::Array, issues ) )
                    return;
                std::size_t count = 0;
                g.ForEachElement( [&]( std::size_t, const Common::Json::Node& ) { ++count; } );
                field.ContainerResize( p, 0 );
                field.ContainerResize( p, count );
                g.ForEachElement(
                     [&]( std::size_t i, const Common::Json::Node& node )
                     {
                         if ( void* element = field.ContainerElementMut( p, i ) )
                             DeserializeReflected( *field.ElementStruct, element, node, issues, resolver );
                     } );
                return;
            }
            if ( field.IsContainer && field.DeserializeContainer )
            {
                field.DeserializeContainer( p, g, issues );
                return;
            }

            switch ( field.Type )
            {
                case FieldType::Bool:
                {
                    // Read beside the field, admitted (FieldValue's RefusalOf: PROPERTY( Refuse ) ), then
                    // stored: a refused value is an error here and the field keeps what it held.
                    bool              read   = *static_cast<bool*>( p );
                    const std::size_t before = issues.size();
                    g.ReadValue( read, issues );
                    if ( issues.size() != before )
                        break;
                    if ( const std::string refusal = RefusalOf( field, read ? 1 : 0 ); !refusal.empty() )
                        g.Report( issues, std::format( "an admitted value ({})", refusal ) );
                    else
                        *static_cast<bool*>( p ) = read;
                    break;
                }
                case FieldType::Int:
                    g.ReadValue( *static_cast<int32_t*>( p ), issues );
                    break;
                case FieldType::UInt:
                    g.ReadValue( *static_cast<uint32_t*>( p ), issues );
                    break;
                case FieldType::Float:
                    g.ReadValue( *static_cast<float*>( p ), issues );
                    break;
                case FieldType::Double:
                    g.ReadValue( *static_cast<double*>( p ), issues );
                    break;
                case FieldType::String:
                    g.ReadValue( *static_cast<std::string*>( p ), issues );
                    break;
                case FieldType::Vec2:
                    g.ReadValue( *static_cast<glm::vec2*>( p ), issues );
                    break;
                case FieldType::Vec3:
                    g.ReadValue( *static_cast<glm::vec3*>( p ), issues );
                    break;
                case FieldType::Vec4:
                    g.ReadValue( *static_cast<glm::vec4*>( p ), issues );
                    break;
                case FieldType::Enum:
                {
                    // Stored as the enumerator's integer, at the width of the field (SerializeReflected).
                    const auto v = g.AsInteger();
                    if ( v && FitsIntBySize( field.Size, v.GetValue() ) )
                    {
                        // An enumerator the enum does not have, or one the field refuses (RefusalOf), is an
                        // error and leaves the field as it was.
                        if ( const std::string refusal = RefusalOf( field, v.GetValue() ); !refusal.empty() )
                            g.Report( issues, std::format( "an admitted enumerator ({})", refusal ) );
                        else
                            WriteIntBySize( p, field.Size, v.GetValue() );
                    }
                    else
                        g.Report( issues, std::format( "integer enumerator of a {}-byte enum", field.Size ) );
                    break;
                }
                case FieldType::AssetHandle:
                {
                    // A raw integer is what the writer emits with no resolver, for every type alike, so
                    // it takes the raw-handle route below; only a reference form reaches the GUID branch.
                    const auto integer = g.AsInteger();
                    if ( IsStoredByGuid( field.Meta.AssetType ) && !integer )
                    {
                        const auto text = g.AsString();
                        if ( g.GetKind() == Kind::Object && resolver != nullptr )
                        {
                            std::string       guid;
                            std::string       path;
                            const std::size_t before = issues.size();
                            g.ReadInto( "Guid", guid, issues );
                            g.ReadInto( "Path", path, issues );
                            // A wrong-typed Guid or Path is an Issue already; resolving the half that did
                            // read would name a different reference than the file states.
                            if ( issues.size() == before )
                                *static_cast<uint64_t*>( p ) =
                                     ResolveGuidRef( *resolver, guid, path, field.Meta.AssetType.c_str(),
                                                     "field '" + g.Where().ToString() + "'" );
                        }
                        else if ( g.GetKind() == Kind::Object || ( text && !text.GetValue().empty() ) )
                        {
                            LOG_ERROR( "[Reflection] Field '{0}' is a {1} reference in a form this build does not "
                                       "read (a {{Guid, Path}} object with no resolver, or a pre-SCNE-30 bare "
                                       "string - run the SceneMigrator); the field keeps its default.",
                                       g.Where().ToString(), field.Meta.AssetType );
                        }
                        else if ( !text )
                            g.Report( issues, "{Guid, Path} object or integer handle" );
                        break;
                    }
                    if ( const auto s = g.AsString() )
                    {
                        // A path/key. Without a resolver there is nothing that can turn it into a handle,
                        // and quietly leaving the field at zero is what made a texture slot look like an
                        // empty slot (DC §1.4).
                        if ( resolver && resolver->FromPath )
                            *static_cast<uint64_t*>( p ) =
                                 resolver->FromPath( s.GetValue(), field.Meta.AssetType );
                        else if ( !s.GetValue().empty() )
                            LOG_ERROR( "[Reflection] Field '{0}' names the asset '{1}' but was deserialized "
                                       "with no asset resolver, so the reference cannot be turned into a "
                                       "handle; the field keeps its default.",
                                       g.Where().ToString(), s.GetValue() );
                        break;
                    }

                    // A RAW HANDLE, read as an exact 64-bit integer. It went through `double` until
                    // 2026-09-05, which silently rounded every handle above 2^53 — measured on a live
                    // one, 5355760296319878840 loaded back as 5355760296319879168. The int64 the file
                    // carries is reinterpreted rather than converted, so handles above 2^63 (which the
                    // path hash produces about half the time) survive as well.
                    if ( integer )
                        *static_cast<uint64_t*>( p ) = static_cast<uint64_t>( integer.GetValue() );
                    else
                        g.Report( issues, "asset path or integer handle" );
                    break;
                }
                case FieldType::Struct: // nested structs are walked by DeserializeReflected's own stack
                default:
                    break;
            }
        }
    } // namespace

    void DeserializeReflected( const TypeInfo& type, void* obj, const Common::Json::Node& src,
                               Common::Json::Issues& issues, const AssetResolver* resolver )
    {
        using Common::Json::Kind;
        if ( !src.ExpectKind( Kind::Object, issues ) )
            return;

        // Reflected structs nest, so the walk keeps its own stack rather than recursing (SerializeReflected
        // explains why); a frame is one struct, finished in field order before its parent resumes, which
        // keeps the Issues in the order a recursive reader reported them.
        struct Frame
        {
            const TypeInfo*    Type;
            std::byte*         Base;
            Common::Json::Node Src;
            std::size_t        Next;
        };
        std::vector<Frame> stack;
        stack.push_back( { &type, static_cast<std::byte*>( obj ), src, 0 } );
        while ( !stack.empty() )
        {
            Frame& top = stack.back();
            if ( top.Next == top.Type->Fields.size() )
            {
                stack.pop_back();
                continue;
            }
            const FieldInfo& field = top.Type->Fields[top.Next++];
            auto             found = top.Src.Find( field.Name );
            // A field renamed with PROPERTY(WasNamed("Old")) is read from its old key in a record written before.
            for ( std::size_t n = 0; !found && n < field.Meta.WasNamed.size(); ++n )
                found = top.Src.Find( field.Meta.WasNamed[n] );
            if ( !found )
                continue; // missing key — keep the field's current value

            void* p = top.Base + field.Offset;
            // A container goes through its typed lambda (ReadField) whatever its element type.
            if ( field.Type == FieldType::Struct && !( field.IsContainer && field.DeserializeContainer ) )
            {
                if ( field.StructType != nullptr && found->ExpectKind( Kind::Object, issues ) )
                    stack.push_back( { field.StructType, static_cast<std::byte*>( p ), *found, 0 } );
                continue;
            }
            ReadField( field, p, *found, issues, resolver );
        }
    }
} // namespace Desert::Reflection
