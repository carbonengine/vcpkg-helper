//
// Created by josephf on 12/11/2026.
//

#include "ProjectResolver.h"

#include <git2.h>

#include <cstdlib>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <system_error>

namespace {

template <typename T, void (*Free)(T*)>
struct GitFree {
    void operator()(T* object) const { Free(object); }
};
using RepositoryPtr = std::unique_ptr<git_repository, GitFree<git_repository, git_repository_free>>;
using ObjectPtr = std::unique_ptr<git_object, GitFree<git_object, git_object_free>>;

// Initialises libgit2 for the lifetime of the object.
class LibGit2Session {
public:
    LibGit2Session() : m_initialised(git_libgit2_init() >= 0) {}
    ~LibGit2Session() {
        if (m_initialised) {
            git_libgit2_shutdown();
        }
    }
    LibGit2Session(const LibGit2Session&) = delete;
    LibGit2Session& operator=(const LibGit2Session&) = delete;
    bool Initialised() const { return m_initialised; }

private:
    bool m_initialised;
};

std::string DescribeGitError(int error_code) {
    const git_error* error = git_error_last();
    std::string message = (error != nullptr && error->message != nullptr) ? error->message : "unknown error";
    return message + " (libgit2 error " + std::to_string(error_code) + ")";
}

struct FetchState {
    bool tried_ssh_agent = false;
    size_t next_ssh_key_file = 0;
    bool tried_default_credentials = false;
    unsigned int last_percent_reported = 101;
};

std::filesystem::path HomeDirectory() {
#ifdef _WIN32
    wchar_t* home = nullptr;
    size_t length = 0;
    if (_wdupenv_s(&home, &length, L"USERPROFILE") != 0 || home == nullptr) {
        return {};
    }
    std::filesystem::path result(home);
    free(home);
    return result;
#else
    const char* home = std::getenv("HOME");
    return home != nullptr ? std::filesystem::path(home) : std::filesystem::path();
#endif
}

// libgit2 expects UTF-8 paths on every platform (path::string() is the ANSI
// code page on Windows).
std::string ToUtf8(const std::filesystem::path& path) {
    const std::u8string utf8 = path.u8string();
    return std::string(utf8.begin(), utf8.end());
}

// libgit2 does not use git's credential helpers. We support SSH keys held by
// ssh-agent, then unencrypted default key files in ~/.ssh (as ssh does), and,
// for HTTPS on Windows, the logged-in user's integrated (NTLM/Negotiate)
// credentials. Anything else fails with an authentication error.
int AcquireCredentials(git_credential** out, const char* /*url*/, const char* username_from_url,
                       unsigned int allowed_types, void* payload) {
    auto* state = static_cast<FetchState*>(payload);
    const char* username = username_from_url != nullptr ? username_from_url : "git";
    if ((allowed_types & GIT_CREDENTIAL_SSH_KEY) != 0) {
        if (!state->tried_ssh_agent) {
            state->tried_ssh_agent = true;
            if (git_credential_ssh_key_from_agent(out, username) == 0) {
                return 0;
            }
        }
        static const char* const key_files[] = {"id_ed25519", "id_ecdsa", "id_rsa"};
        const auto ssh_directory = HomeDirectory() / ".ssh";
        while (state->next_ssh_key_file < std::size(key_files)) {
            const auto private_key = ssh_directory / key_files[state->next_ssh_key_file++];
            std::error_code error;
            if (!std::filesystem::is_regular_file(private_key, error)) {
                continue;
            }
            auto public_key = private_key;
            public_key += ".pub";
            const std::string private_key_string = ToUtf8(private_key);
            const std::string public_key_string = ToUtf8(public_key);
            const bool has_public_key = std::filesystem::is_regular_file(public_key, error);
            if (git_credential_ssh_key_new(out, username, has_public_key ? public_key_string.c_str() : nullptr,
                                           private_key_string.c_str(), nullptr) == 0) {
                return 0;
            }
        }
    }
    if ((allowed_types & GIT_CREDENTIAL_DEFAULT) != 0 && !state->tried_default_credentials) {
        state->tried_default_credentials = true;
        return git_credential_default_new(out);
    }
    return GIT_EAUTH;
}

int ReportTransferProgress(const git_indexer_progress* progress, void* payload) {
    auto* state = static_cast<FetchState*>(payload);
    if (progress->total_objects == 0) {
        return 0;
    }
    const unsigned int percent = static_cast<unsigned int>(100ull * progress->received_objects / progress->total_objects);
    if (percent != state->last_percent_reported) {
        state->last_percent_reported = percent;
        std::cout << "\rReceiving objects: " << percent << "% (" << progress->received_objects << "/"
                  << progress->total_objects << ")" << std::flush;
        if (progress->received_objects == progress->total_objects) {
            std::cout << std::endl;
        }
    }
    return 0;
}

// Resolves a ref the way `git checkout <ref>` would for our purposes: a tag,
// commit, full ref name or any other revision expression, falling back to a
// branch on origin. Returns nullptr and fills error_message on failure.
ObjectPtr ResolveRevision(git_repository* repository, const std::string& ref, std::string& error_message) {
    git_object* object = nullptr;
    int result = git_revparse_single(&object, repository, ref.c_str());
    if (result == 0) {
        return ObjectPtr(object);
    }
    error_message = DescribeGitError(result);

    const std::string remote_branch = "origin/" + ref;
    if (git_revparse_single(&object, repository, remote_branch.c_str()) == 0) {
        return ObjectPtr(object);
    }
    return nullptr;
}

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

    LibGit2Session libgit2;
    if (!libgit2.Initialised()) {
        std::cerr << "Could not initialise libgit2" << std::endl;
        exit(-1);
    }

    auto git_clone_path = std::filesystem::temp_directory_path();
    git_clone_path.append(".temporary_clone_dir");
    std::filesystem::create_directory(git_clone_path);

    // The URL and ref are handed to libgit2 as plain strings: no shell and no
    // git command line are involved, so they cannot inject commands or options.
    RepositoryPtr repository;
    {
        std::cout << "cloning " << m_locator.git_url << " into " << git_clone_path << " ..." << std::endl;
        FetchState fetch_state;
        git_clone_options clone_options = GIT_CLONE_OPTIONS_INIT;
        clone_options.checkout_opts.checkout_strategy = GIT_CHECKOUT_NONE; // the ref is checked out below
        clone_options.fetch_opts.download_tags = GIT_REMOTE_DOWNLOAD_TAGS_ALL; // like `git fetch --tags`
        clone_options.fetch_opts.callbacks.credentials = AcquireCredentials;
        clone_options.fetch_opts.callbacks.transfer_progress = ReportTransferProgress;
        clone_options.fetch_opts.callbacks.payload = &fetch_state;

        git_repository* raw_repository = nullptr;
        const int result = git_clone(&raw_repository, m_locator.git_url.c_str(),
                                     ToUtf8(git_clone_path).c_str(), &clone_options);
        repository.reset(raw_repository);
        if (result != 0) {
            FailResolve("Error cloning git url: " + m_locator.git_url, DescribeGitError(result), git_clone_path);
        }
        std::cout << "done." << std::endl;
    }

    {
        std::cout << "checking out " << m_locator.git_ref << " ..." << std::endl;
        std::string error_message;
        ObjectPtr target = ResolveRevision(repository.get(), m_locator.git_ref, error_message);
        if (!target) {
            FailResolve("Error checking out git ref: " + m_locator.git_ref, error_message, git_clone_path);
        }

        git_object* raw_commit = nullptr;
        int result = git_object_peel(&raw_commit, target.get(), GIT_OBJECT_COMMIT);
        ObjectPtr commit(raw_commit);
        if (result != 0) {
            FailResolve("Error checking out git ref: " + m_locator.git_ref, DescribeGitError(result), git_clone_path);
        }

        // The working tree is empty and ours, so force-create every file.
        git_checkout_options checkout_options = GIT_CHECKOUT_OPTIONS_INIT;
        checkout_options.checkout_strategy = GIT_CHECKOUT_FORCE;
        result = git_checkout_tree(repository.get(), commit.get(), &checkout_options);
        if (result == 0) {
            result = git_repository_set_head_detached(repository.get(), git_object_id(commit.get()));
        }
        if (result != 0) {
            FailResolve("Error checking out git ref: " + m_locator.git_ref, DescribeGitError(result), git_clone_path);
        }

        const std::string commit_id = git_oid_tostr_s(git_object_id(commit.get()));
        const char* summary = git_commit_summary(reinterpret_cast<git_commit*>(commit.get()));
        std::cout << "HEAD is now at " << commit_id.substr(0, 10) << " " << (summary != nullptr ? summary : "")
                  << std::endl;
        std::cout << "done." << std::endl;
    }

    // Free libgit2 objects before the session shuts libgit2 down.
    repository.reset();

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
