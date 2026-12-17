#ifndef BUILDTOOL_GIT_H
#define BUILDTOOL_GIT_H

#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>

// Declared by <git2.h>; only Git.cpp includes libgit2's headers.
struct git_repository;

// A small wrapper around the parts of libgit2 that vcpkg-helper needs. URLs,
// refs and paths are passed to libgit2 as plain strings: no shell and no git
// command line are involved.
namespace git {

// Thrown when a libgit2 call fails. what() holds libgit2's error message.
class Error : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Initialises libgit2 for the lifetime of the object. Create one before using
// Repository, and keep it alive until every Repository has been destroyed.
class Session {
public:
    Session(); // throws Error
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
};

struct Commit {
    std::string id;      // full hex object id
    std::string summary; // first line of the commit message
};

class Repository {
public:
    // Clones url into directory, which must be missing or empty. Fetches all
    // tags (like `git fetch --tags`) and checks nothing out. Prints transfer
    // progress to std::cout.
    //
    // Credentials, in order: SSH keys in ssh-agent; unencrypted
    // ~/.ssh/id_ed25519, id_ecdsa and id_rsa; Windows integrated
    // (NTLM/Negotiate) sign-in for HTTPS. git credential helpers are not used.
    // For SSH, ~/.ssh/known_hosts is enforced. Throws Error.
    static Repository Clone(const std::string& url, const std::filesystem::path& directory);

    // Resolves ref like `git checkout <ref>` would (a tag, commit, full ref
    // name or other revision expression, falling back to origin/<ref> for
    // remote branches) and checks out that commit with a detached HEAD,
    // overwriting files in the working tree. Throws Error.
    Commit CheckoutDetached(const std::string& ref);

    Repository(Repository&&) noexcept = default;
    Repository& operator=(Repository&&) noexcept = default;
    ~Repository() = default;

private:
    struct Free {
        void operator()(git_repository* repository) const;
    };

    explicit Repository(git_repository* repository);

    std::unique_ptr<git_repository, Free> m_repository;
};

} // namespace git

#endif //BUILDTOOL_GIT_H
