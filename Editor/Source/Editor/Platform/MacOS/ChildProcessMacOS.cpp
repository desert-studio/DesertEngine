#include <Editor/Platform/ChildProcess.hpp>

#include <cerrno>
#include <crt_externs.h>
#include <cstring>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>

#include <string>
#include <vector>

namespace Desert::Editor::Platform
{
    Common::ResultStr<int> RunChildProcess( const std::filesystem::path&    executable,
                                            const std::vector<std::string>& arguments,
                                            const std::filesystem::path&    outputFile )
    {
        posix_spawn_file_actions_t actions;
        if ( const int error = posix_spawn_file_actions_init( &actions ); error != 0 )
            return Common::MakeFormattedError<int>( "cannot prepare the child's files: {}",
                                                    std::strerror( error ) );

        const std::string output = outputFile.string();
        int               error  = posix_spawn_file_actions_addopen( &actions, 0, "/dev/null", O_RDONLY, 0 );
        if ( error == 0 )
            error = posix_spawn_file_actions_addopen( &actions, 1, output.c_str(), O_WRONLY | O_CREAT | O_TRUNC,
                                                      0644 );
        if ( error == 0 )
            error = posix_spawn_file_actions_adddup2( &actions, 1, 2 );
        if ( error != 0 )
        {
            posix_spawn_file_actions_destroy( &actions );
            return Common::MakeFormattedError<int>( "cannot route the child's output to {}: {}", output,
                                                    std::strerror( error ) );
        }

        const std::string  program = executable.string();
        std::vector<char*> argv;
        argv.reserve( arguments.size() + 2 );
        argv.push_back( const_cast<char*>( program.c_str() ) );
        for ( const std::string& argument : arguments )
            argv.push_back( const_cast<char*>( argument.c_str() ) );
        argv.push_back( nullptr );

        pid_t child = 0;
        error       = posix_spawn( &child, program.c_str(), &actions, nullptr, argv.data(), *_NSGetEnviron() );
        posix_spawn_file_actions_destroy( &actions );
        if ( error != 0 )
            return Common::MakeFormattedError<int>( "cannot start {}: {}", program, std::strerror( error ) );

        int status = 0;
        while ( waitpid( child, &status, 0 ) < 0 )
        {
            if ( errno != EINTR )
                return Common::MakeFormattedError<int>( "cannot wait for {}: {}", program,
                                                        std::strerror( errno ) );
        }
        if ( WIFEXITED( status ) )
            return Common::MakeSuccess( WEXITSTATUS( status ) );
        return Common::MakeSuccess( 128 + ( WIFSIGNALED( status ) ? WTERMSIG( status ) : 0 ) );
    }
} // namespace Desert::Editor::Platform
