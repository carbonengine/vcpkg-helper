//
// Created by josephf on 12/11/2026.
//

#include "ProjectResolver.h"

#include "ProcessRunner.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <system_error>
#include <vector>

namespace {

// Runs "git <git_args...>" without a shell. Returns true if git exited with 0.
bool RunGit(std::vector<std::string> git_args, const std::filesystem::path& working_dir = {}) {
    git_args.insert(git_args.begin(), "git");
    const std::string description = DescribeCommand(git_args);
    std::cout << "running '" << description << "' ..." << std::endl;
    try {
        const int exit_code = RunProcess(git_args, working_dir);
        if (exit_code != 0) {
            std::cerr << "'" << description << "' failed with exit code " << exit_code << std::endl;
            return false;
        }
    } catch (const std::system_error& error) {
        std::cerr << "could not run '" << description << "': " << error.what() << std::endl;
        return false;
    }
    std::cout << "done." << std::endl;
    return true;
}

// Values passed to git as positional arguments must not be empty or look like
// an option (e.g. "--upload-pack=...").
bool IsSafeGitArgument(const std::string& value) {
    return !value.empty() && value.front() != '-';
}

[[noreturn]] void FailResolve(const std::string& message, const std::filesystem::path& git_clone_path) {
    std::cerr << message << std::endl;
    std::error_code ignored;
    std::filesystem::remove_all(git_clone_path, ignored);
    exit(-1);
}

} // namespace


std::filesystem::path ProjectResolver::Resolve() {
    if (m_locator.type == ProjectLocatorType::LOCAL) {
        return m_locator.localPath;
    }

    if (!IsSafeGitArgument(m_locator.git_url)) {
        std::cerr << "Invalid git url: '" << m_locator.git_url << "' (must not be empty or start with '-')" << std::endl;
        exit(-1);
    }
    if (!IsSafeGitArgument(m_locator.git_ref)) {
        std::cerr << "Invalid git ref: '" << m_locator.git_ref << "' (must not be empty or start with '-')" << std::endl;
        exit(-1);
    }

    auto git_clone_path = std::filesystem::temp_directory_path();
    git_clone_path.append(".temporary_clone_dir");
    std::filesystem::create_directory(git_clone_path);

    if (!RunGit({"clone", "--", m_locator.git_url, git_clone_path.string()})) {
        FailResolve("Error cloning git url: " + m_locator.git_url, git_clone_path);
    }

    if (!RunGit({"fetch", "--tags"}, git_clone_path)) {
        FailResolve("Error fetching tags", git_clone_path);
    }

    if (!RunGit({"checkout", m_locator.git_ref}, git_clone_path)) {
        FailResolve("Error checking out git ref: " + m_locator.git_ref, git_clone_path);
    }

    m_path_to_cloned_repo = git_clone_path;

    return git_clone_path;
}

void ProjectResolver::Clean() {
    if (m_locator.type == ProjectLocatorType::LOCAL) {
        return;
    }

    std::uintmax_t code = std::filesystem::remove_all(m_path_to_cloned_repo);
    if (code == -1) {
        std::cout << "Could not delete " << m_path_to_cloned_repo << std::endl;
        std::cout << "Error Code " << code << std::endl;
    }

}
