#include "Git.h"

#include <git2.h>

#include <cstdlib>
#include <iostream>
#include <iterator>
#include <system_error>

namespace git {

namespace {

struct ObjectFree {
    void operator()(git_object* object) const { git_object_free(object); }
};
using ObjectPtr = std::unique_ptr<git_object, ObjectFree>;

// Builds an Error from libgit2's last error for a call that returned error_code.
Error LastError(int error_code) {
    const git_error* error = git_error_last();
    std::string message = (error != nullptr && error->message != nullptr) ? error->message : "unknown error";
    return Error(message + " (libgit2 error " + std::to_string(error_code) + ")");
}

void Check(int result) {
    if (result < 0) {
        throw LastError(result);
    }
}

// libgit2 expects UTF-8 paths on every platform (path::string() is the ANSI
// code page on Windows).
std::string ToUtf8(const std::filesystem::path& path) {
    const std::u8string utf8 = path.u8string();
    return std::string(utf8.begin(), utf8.end());
}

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

struct FetchState {
    bool tried_ssh_agent = false;
    size_t next_ssh_key_file = 0;
    bool tried_default_credentials = false;
    unsigned int last_percent_reported = 101;
};

// Called by libgit2 until it returns credentials that work or an error.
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

ObjectPtr ResolveRevision(git_repository* repository, const std::string& ref) {
    git_object* object = nullptr;
    const int result = git_revparse_single(&object, repository, ref.c_str());
    if (result == 0) {
        return ObjectPtr(object);
    }
    // Report the error for the ref as given, not for the origin/ fallback.
    Error error = LastError(result);

    const std::string remote_branch = "origin/" + ref;
    if (git_revparse_single(&object, repository, remote_branch.c_str()) == 0) {
        return ObjectPtr(object);
    }
    throw error;
}

} // namespace

Session::Session() {
    Check(git_libgit2_init());
}

Session::~Session() {
    git_libgit2_shutdown();
}

void Repository::Free::operator()(git_repository* repository) const {
    git_repository_free(repository);
}

Repository::Repository(git_repository* repository) : m_repository(repository) {}

Repository Repository::Clone(const std::string& url, const std::filesystem::path& directory) {
    FetchState fetch_state;
    git_clone_options options = GIT_CLONE_OPTIONS_INIT;
    options.checkout_opts.checkout_strategy = GIT_CHECKOUT_NONE;
    options.fetch_opts.download_tags = GIT_REMOTE_DOWNLOAD_TAGS_ALL;
    options.fetch_opts.callbacks.credentials = AcquireCredentials;
    options.fetch_opts.callbacks.transfer_progress = ReportTransferProgress;
    options.fetch_opts.callbacks.payload = &fetch_state;

    git_repository* repository = nullptr;
    const int result = git_clone(&repository, url.c_str(), ToUtf8(directory).c_str(), &options);
    Repository cloned(repository);
    Check(result);
    return cloned;
}

Commit Repository::CheckoutDetached(const std::string& ref) {
    const ObjectPtr target = ResolveRevision(m_repository.get(), ref);

    git_object* raw_commit = nullptr;
    const int result = git_object_peel(&raw_commit, target.get(), GIT_OBJECT_COMMIT);
    const ObjectPtr commit(raw_commit);
    Check(result);

    git_checkout_options options = GIT_CHECKOUT_OPTIONS_INIT;
    options.checkout_strategy = GIT_CHECKOUT_FORCE;
    Check(git_checkout_tree(m_repository.get(), commit.get(), &options));
    Check(git_repository_set_head_detached(m_repository.get(), git_object_id(commit.get())));

    const char* summary = git_commit_summary(reinterpret_cast<git_commit*>(commit.get()));
    return Commit{git_oid_tostr_s(git_object_id(commit.get())), summary != nullptr ? summary : ""};
}

} // namespace git
