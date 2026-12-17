#include "ProcessRunner.h"

#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

// Make sure anything we have buffered appears before the child's output.
void FlushOutput() {
    std::cout.flush();
    std::cerr.flush();
    std::clog.flush();
    std::fflush(nullptr);
}

#ifdef _WIN32

// argv arrives in the active code page, so convert from CP_ACP.
std::wstring Widen(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int length = MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                                "could not convert argument '" + text + "' to UTF-16");
    }
    std::wstring wide(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
    return wide;
}

// Appends one argument to a command line so that CommandLineToArgvW (and the
// MSVC CRT) parse it back to exactly the same string.
void AppendQuotedArgument(std::wstring& command_line, const std::wstring& argument) {
    if (!argument.empty() && argument.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        command_line += argument;
        return;
    }

    command_line += L'"';
    for (auto it = argument.begin();; ++it) {
        size_t backslashes = 0;
        while (it != argument.end() && *it == L'\\') {
            ++it;
            ++backslashes;
        }

        if (it == argument.end()) {
            // Double the trailing backslashes so the closing quote stays a quote.
            command_line.append(backslashes * 2, L'\\');
            break;
        }
        if (*it == L'"') {
            // Escape the backslashes and the embedded quote itself.
            command_line.append(backslashes * 2 + 1, L'\\');
            command_line += L'"';
        } else {
            // Backslashes not followed by a quote are literal.
            command_line.append(backslashes, L'\\');
            command_line += *it;
        }
    }
    command_line += L'"';
}

#endif

} // namespace

#ifdef _WIN32

int RunProcess(const std::vector<std::string>& args, const std::filesystem::path& working_directory) {
    if (args.empty()) {
        throw std::invalid_argument("RunProcess: args must not be empty");
    }

    std::wstring command_line;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i != 0) {
            command_line += L' ';
        }
        AppendQuotedArgument(command_line, Widen(args[i]));
    }

    STARTUPINFOW startup_info{};
    startup_info.cb = sizeof(startup_info);
    PROCESS_INFORMATION process_info{};

    FlushOutput();

    // lpApplicationName = nullptr makes CreateProcessW search PATH for args[0].
    // No cmd.exe is involved, so nothing in the arguments is interpreted.
    const BOOL created = CreateProcessW(
        nullptr,
        command_line.data(),
        nullptr,
        nullptr,
        TRUE,
        0,
        nullptr,
        working_directory.empty() ? nullptr : working_directory.c_str(),
        &startup_info,
        &process_info);
    if (!created) {
        const DWORD error = GetLastError();
        std::string message = "could not start '" + args[0] + "'";
        if (!working_directory.empty()) {
            message += " in '" + working_directory.string() + "'";
        }
        throw std::system_error(static_cast<int>(error), std::system_category(), message);
    }

    WaitForSingleObject(process_info.hProcess, INFINITE);
    DWORD exit_code = 0;
    const BOOL got_exit_code = GetExitCodeProcess(process_info.hProcess, &exit_code);
    const DWORD error = GetLastError();
    CloseHandle(process_info.hThread);
    CloseHandle(process_info.hProcess);
    if (!got_exit_code) {
        throw std::system_error(static_cast<int>(error), std::system_category(),
                                "could not read exit code of '" + args[0] + "'");
    }
    return static_cast<int>(exit_code);
}

#else

int RunProcess(const std::vector<std::string>& args, const std::filesystem::path& working_directory) {
    if (args.empty()) {
        throw std::invalid_argument("RunProcess: args must not be empty");
    }

    // Build everything the child needs before fork(): only async-signal-safe
    // calls are allowed between fork() and exec.
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& arg : args) {
        argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);

    const std::string working_directory_string = working_directory.string();
    const char* child_working_directory = working_directory.empty() ? nullptr : working_directory_string.c_str();

    // The child reports a failed chdir/exec through this pipe. The write end
    // is close-on-exec, so a successful exec closes it and the parent reads EOF.
    int error_pipe[2];
    if (pipe(error_pipe) != 0) {
        throw std::system_error(errno, std::generic_category(), "pipe failed");
    }
    for (int fd : error_pipe) {
        if (fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
            const int error = errno;
            close(error_pipe[0]);
            close(error_pipe[1]);
            throw std::system_error(error, std::generic_category(), "fcntl(FD_CLOEXEC) failed");
        }
    }

    // stage 1: chdir failed, stage 2: exec failed.
    struct ChildFailure {
        int stage;
        int error;
    };

    FlushOutput();

    const pid_t pid = fork();
    if (pid < 0) {
        const int error = errno;
        close(error_pipe[0]);
        close(error_pipe[1]);
        throw std::system_error(error, std::generic_category(), "fork failed");
    }

    if (pid == 0) {
        close(error_pipe[0]);
        ChildFailure failure{0, 0};
        if (child_working_directory != nullptr && chdir(child_working_directory) != 0) {
            failure = {1, errno};
        } else {
            execvp(argv[0], argv.data());
            failure = {2, errno};
        }
        const ssize_t ignored = write(error_pipe[1], &failure, sizeof(failure));
        (void)ignored;
        _exit(127);
    }

    close(error_pipe[1]);

    ChildFailure failure{0, 0};
    ssize_t bytes_read;
    do {
        bytes_read = read(error_pipe[0], &failure, sizeof(failure));
    } while (bytes_read < 0 && errno == EINTR);
    close(error_pipe[0]);

    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0) {
        throw std::system_error(errno, std::generic_category(), "waitpid failed for '" + args[0] + "'");
    }

    if (bytes_read == static_cast<ssize_t>(sizeof(failure))) {
        if (failure.stage == 1) {
            throw std::system_error(failure.error, std::generic_category(),
                                    "could not change to working directory '" + working_directory_string + "'");
        }
        throw std::system_error(failure.error, std::generic_category(), "could not start '" + args[0] + "'");
    }

    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return -1;
}

#endif

std::string DescribeCommand(const std::vector<std::string>& args) {
    std::string description;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i != 0) {
            description += ' ';
        }
        const std::string& arg = args[i];
        if (!arg.empty() && arg.find_first_of(" \t\n\v\"'") == std::string::npos) {
            description += arg;
            continue;
        }
        description += '"';
        for (char c : arg) {
            if (c == '"') {
                description += '\\';
            }
            description += c;
        }
        description += '"';
    }
    return description;
}
