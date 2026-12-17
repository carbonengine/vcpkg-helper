#ifndef BUILDTOOL_PROCESSRUNNER_H
#define BUILDTOOL_PROCESSRUNNER_H

#include <filesystem>
#include <string>
#include <vector>

// Runs a program and waits for it to finish, without going through a shell.
//
// args[0] is the program, looked up on PATH; the remaining entries are passed
// to it verbatim, so shell metacharacters in them have no special meaning.
// The child inherits this process's stdin/stdout/stderr. If working_directory
// is not empty the child runs there; this process's working directory is left
// unchanged.
//
// Returns the child's exit code (on POSIX, 128 + signal number if the child
// was killed by a signal).
// Throws std::invalid_argument if args is empty, and std::system_error if the
// program could not be started (not found, not executable, bad working
// directory, ...).
int RunProcess(const std::vector<std::string>& args,
               const std::filesystem::path& working_directory = {});

// Formats a command for log messages only. Arguments that are empty or contain
// whitespace or quotes are wrapped in double quotes. The result is not meant to
// be passed to a shell.
std::string DescribeCommand(const std::vector<std::string>& args);

#endif //BUILDTOOL_PROCESSRUNNER_H
