//
// Created by josephf on 12/11/2026.
//

#include "ProjectResolver.h"

#include "Git.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <system_error>

namespace {

// No legitimate URL or ref starts with '-', and an empty value is always a mistake.
bool IsPlausibleGitValue(const std::string& value) {
    return !value.empty() && value.front() != '-';
}

[[noreturn]] void FailResolve(const std::string& message, const std::string& reason,
                              const std::filesystem::path& git_clone_path) {
    if (!reason.empty()) {
        std::cerr << reason << std::endl;
    }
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

    if (!IsPlausibleGitValue(m_locator.git_url)) {
        std::cerr << "Invalid git url: '" << m_locator.git_url << "' (must not be empty or start with '-')" << std::endl;
        exit(-1);
    }
    if (!IsPlausibleGitValue(m_locator.git_ref)) {
        std::cerr << "Invalid git ref: '" << m_locator.git_ref << "' (must not be empty or start with '-')" << std::endl;
        exit(-1);
    }

    auto git_clone_path = std::filesystem::temp_directory_path();
    git_clone_path.append(".temporary_clone_dir");
    std::filesystem::create_directory(git_clone_path);

    // Which step failed, for the error message if a git::Error is thrown.
    std::string failure_message = "Could not initialise libgit2";
    try {
        const git::Session session;

        failure_message = "Error cloning git url: " + m_locator.git_url;
        std::cout << "cloning " << m_locator.git_url << " into " << git_clone_path << " ..." << std::endl;
        git::Repository repository = git::Repository::Clone(m_locator.git_url, git_clone_path);
        std::cout << "done." << std::endl;

        failure_message = "Error checking out git ref: " + m_locator.git_ref;
        std::cout << "checking out " << m_locator.git_ref << " ..." << std::endl;
        const git::Commit commit = repository.CheckoutDetached(m_locator.git_ref);
        std::cout << "HEAD is now at " << commit.id.substr(0, 10) << " " << commit.summary << std::endl;
        std::cout << "done." << std::endl;
    } catch (const git::Error& error) {
        FailResolve(failure_message, error.what(), git_clone_path);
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
