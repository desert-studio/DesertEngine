#include <Editor/Platform/ChildProcess.hpp>

#include <Windows.h>

#include <string>
#include <string_view>

namespace Desert::Editor::Platform
{
    namespace
    {
        std::wstring Widen( std::string_view text )
        {
            if ( text.empty() )
                return {};
            const int size =
                 MultiByteToWideChar( CP_UTF8, 0, text.data(), static_cast<int>( text.size() ), nullptr, 0 );
            std::wstring wide( static_cast<size_t>( size ), L'\0' );
            MultiByteToWideChar( CP_UTF8, 0, text.data(), static_cast<int>( text.size() ), wide.data(), size );
            return wide;
        }

        // One argument as CommandLineToArgvW reads it back: quoted when it holds a space, a tab or a quote (or is
        // empty); a quote is escaped, and a run of backslashes is doubled where a quote follows it.
        void AppendQuoted( std::wstring& line, const std::wstring& argument )
        {
            if ( !argument.empty() && argument.find_first_of( L" \t\n\v\"" ) == std::wstring::npos )
            {
                line += argument;
                return;
            }
            line += L'"';
            size_t backslashes = 0;
            for ( const wchar_t c : argument )
            {
                if ( c == L'\\' )
                {
                    ++backslashes;
                    continue;
                }
                if ( c == L'"' )
                    line.append( backslashes * 2 + 1, L'\\' );
                else
                    line.append( backslashes, L'\\' );
                backslashes = 0;
                line += c;
            }
            line.append( backslashes * 2, L'\\' );
            line += L'"';
        }
    } // namespace

    Common::ResultStr<int> RunChildProcess( const std::filesystem::path&    executable,
                                            const std::vector<std::string>& arguments,
                                            const std::filesystem::path&    outputFile )
    {
        SECURITY_ATTRIBUTES inheritable{ sizeof( SECURITY_ATTRIBUTES ), nullptr, TRUE };
        const HANDLE        output = CreateFileW( outputFile.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inheritable,
                                                  CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr );
        if ( output == INVALID_HANDLE_VALUE )
            return Common::MakeFormattedError<int>( "cannot create the output file {} (error {})",
                                                    outputFile.string(), GetLastError() );
        const HANDLE input = CreateFileW( L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable,
                                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr );
        if ( input == INVALID_HANDLE_VALUE )
        {
            const DWORD error = GetLastError();
            CloseHandle( output );
            return Common::MakeFormattedError<int>( "cannot open NUL for the child's input (error {})", error );
        }

        // Only these two handles reach the child (PROC_THREAD_ATTRIBUTE_HANDLE_LIST), whatever else of the editor
        // is inheritable at this moment.
        HANDLE inherited[2]   = { output, input };
        SIZE_T attributeBytes = 0;
        InitializeProcThreadAttributeList( nullptr, 1, 0, &attributeBytes );
        std::string                        attributeStorage( attributeBytes, '\0' );
        const LPPROC_THREAD_ATTRIBUTE_LIST attributes =
             reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>( attributeStorage.data() );
        if ( !InitializeProcThreadAttributeList( attributes, 1, 0, &attributeBytes ) ||
             !UpdateProcThreadAttribute( attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                         sizeof( inherited ), nullptr, nullptr ) )
        {
            const DWORD error = GetLastError();
            CloseHandle( output );
            CloseHandle( input );
            return Common::MakeFormattedError<int>( "cannot prepare the child's handle list (error {})", error );
        }

        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb         = sizeof( startup );
        startup.StartupInfo.dwFlags    = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput  = input;
        startup.StartupInfo.hStdOutput = output;
        startup.StartupInfo.hStdError  = output;
        startup.lpAttributeList        = attributes;

        std::wstring commandLine;
        AppendQuoted( commandLine, executable.wstring() );
        for ( const std::string& argument : arguments )
        {
            commandLine += L' ';
            AppendQuoted( commandLine, Widen( argument ) );
        }

        PROCESS_INFORMATION process{};
        const BOOL  started    = CreateProcessW( executable.c_str(), commandLine.data(), nullptr, nullptr, TRUE,
                                                 CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                                                 &startup.StartupInfo, &process );
        const DWORD startError = GetLastError();
        DeleteProcThreadAttributeList( attributes );
        CloseHandle( output );
        CloseHandle( input );
        if ( !started )
            return Common::MakeFormattedError<int>( "cannot start {} (error {})", executable.string(),
                                                    startError );

        CloseHandle( process.hThread );
        const DWORD waited   = WaitForSingleObject( process.hProcess, INFINITE );
        DWORD       exitCode = 0;
        const BOOL  read     = waited == WAIT_OBJECT_0 && GetExitCodeProcess( process.hProcess, &exitCode );
        const DWORD error    = GetLastError();
        CloseHandle( process.hProcess );
        if ( !read )
            return Common::MakeFormattedError<int>( "cannot wait for {} (error {})", executable.string(), error );
        return Common::MakeSuccess( static_cast<int>( exitCode ) );
    }
} // namespace Desert::Editor::Platform
