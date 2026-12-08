#pragma once

#include <Common/Core/ResultStr.hpp>

#include <filesystem>
#include <string>
#include <vector>

// A CHILD PROCESS STARTED WITHOUT A SHELL. The argument list goes to the operating system as a list
// (CreateProcessW with each argument quoted by the CommandLineToArgvW rules; posix_spawn with an argv array), so a
// path holding spaces, quotes, `$` or a backtick is one argument and nothing else - the splice std::system makes
// of a command line (BuildSettingsPanel.cpp, "REVEAL IS macOS-ONLY ON PURPOSE") cannot happen here.
//
// One implementation per platform: Platform/Windows/ChildProcessWindows.cpp, Platform/MacOS/ChildProcessMacOS.cpp;
// Editor/CMakeLists.txt compiles the one of the host.
namespace Desert::Editor::Platform
{
    /// Runs @p executable with @p arguments (UTF-8, without the program name), standard output and standard error
    /// both written to @p outputFile (created or truncated), standard input empty, and waits for it to end.
    /// Success holds the child's exit code (128 + the signal for a child a signal ended); an error says why the
    /// child could not be started or waited for.
    [[nodiscard]] Common::ResultStr<int> RunChildProcess( const std::filesystem::path&    executable,
                                                          const std::vector<std::string>& arguments,
                                                          const std::filesystem::path&    outputFile );
} // namespace Desert::Editor::Platform
