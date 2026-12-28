#pragma once

#include "secure_file_io.hpp"

namespace ny::detail {

// Atomically publish a regular file under a confirmed Linux root, synchronizing
// a private staging inode and the anchored destination directory. When replace
// is false, any existing destination entry makes publication fail.
AtomicFileWrite publish_verified_rooted_file_utf8(const std::string &root,
    const std::string &root_identity, const std::string &relative,
    const std::vector<char> &bytes, bool replace = true);

} // namespace ny::detail
