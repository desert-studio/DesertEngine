#include <Editor/Import/Blend/BlenderProcess.hpp>

#include <Editor/Platform/ChildProcess.hpp>

#include <Common/Core/Logger.hpp>
#include <Common/Utilities/FileSystem.hpp>

#include <charconv>
#include <string_view>

namespace Desert::Editor
{
    namespace
    {
        // How much of Blender's output an error carries: the Python traceback or the refusal is at its end.
        constexpr size_t kOutputTailLines = 30;

        // "Blender 4.2" -> {4, 2}; "Blender 10.1" sorts after "Blender 9.6", which a string order would not.
        std::vector<int> VersionOf( const std::string& folderName )
        {
            std::vector<int> version;
            const char*      at  = folderName.data();
            const char*      end = at + folderName.size();
            while ( at != end )
            {
                if ( *at < '0' || *at > '9' )
                {
                    ++at;
                    continue;
                }
                int number = 0;
                at         = std::from_chars( at, end, number ).ptr;
                version.push_back( number );
            }
            return version;
        }

        std::string OutputTail( const std::filesystem::path& outputLog )
        {
            const auto output = Common::Utils::FileSystem::ReadFileContent( outputLog );
            if ( !output )
                return "(no output: " + output.GetError() + ")";
            const std::string_view text = output.GetValue();
            size_t                 from = text.size();
            for ( size_t lines = 0; from > 0 && lines <= kOutputTailLines; )
            {
                --from;
                if ( text[from] == '\n' )
                    ++lines;
            }
            return std::string( text.substr( from ) );
        }
    } // namespace

    Common::ResultStr<std::filesystem::path> FindBlenderExe()
    {
        namespace fs = std::filesystem;
        std::error_code ec;

        for ( const char* root :
              { "C:/Program Files/Blender Foundation", "C:/Program Files (x86)/Blender Foundation" } )
        {
            fs::path         best;
            std::vector<int> bestVersion;
            for ( const auto& dir : fs::directory_iterator( root, ec ) )
            {
                const fs::path exe = dir.path() / "blender.exe";
                if ( !fs::is_regular_file( exe, ec ) )
                    continue;
                std::vector<int> version = VersionOf( dir.path().filename().string() );
                if ( best.empty() || version > bestVersion )
                {
                    best        = exe;
                    bestVersion = std::move( version );
                }
            }
            if ( !best.empty() )
                return Common::MakeSuccess( std::move( best ) );
        }

        for ( char drive = 'C'; drive <= 'H'; ++drive )
        {
            for ( const char* library :
                  { "Steam/steamapps/common/Blender", "SteamLibrary/steamapps/common/Blender",
                    "Program Files (x86)/Steam/steamapps/common/Blender",
                    "Games/SteamLibrary/steamapps/common/Blender" } )
            {
                fs::path exe = fs::path( std::string( 1, drive ) + ":/" ) / library / "blender.exe";
                if ( fs::is_regular_file( exe, ec ) )
                    return Common::MakeSuccess( std::move( exe ) );
            }
        }

        fs::path bundle = "/Applications/Blender.app/Contents/MacOS/Blender";
        if ( fs::is_regular_file( bundle, ec ) )
            return Common::MakeSuccess( std::move( bundle ) );

        return Common::MakeError<fs::path>(
             "Blender is not installed where the editor looks: <Program Files>/Blender Foundation/Blender X.Y, "
             "<drive C..H>/(Steam|SteamLibrary|Program Files "
             "(x86)/Steam|Games/SteamLibrary)/steamapps/common/Blender, "
             "/Applications/Blender.app" );
    }

    Common::BoolResultStr RunBlenderScript( const std::filesystem::path&    blend,
                                            const std::filesystem::path&    script,
                                            const std::vector<std::string>& scriptArguments,
                                            const std::filesystem::path&    outputLog )
    {
        const auto blender = FindBlenderExe();
        if ( !blender )
            return Common::MakeError( blender.GetError() );

        std::vector<std::string> arguments = { "--background", "--factory-startup",  "--disable-autoexec",
                                               Platform::Utf8Argument( blend ), "--python-exit-code", "1",
                                               "--python",     Platform::Utf8Argument( script ),      "--" };
        arguments.insert( arguments.end(), scriptArguments.begin(), scriptArguments.end() );

        LOG_INFO( "[Blend] {} runs {} over {}", blender.GetValue().string(), script.filename().string(),
                  blend.string() );
        const auto exitCode = Platform::RunChildProcess( blender.GetValue(), arguments, outputLog );
        if ( !exitCode )
            return Common::MakeError( exitCode.GetError() );
        if ( exitCode.GetValue() != 0 )
            return Common::MakeFormattedError( "Blender exited with code {} running {} over {} (output {}):\n{}",
                                               exitCode.GetValue(), script.filename().string(), blend.string(),
                                               outputLog.string(), OutputTail( outputLog ) );
        return Common::MakeSuccess( true );
    }
} // namespace Desert::Editor
