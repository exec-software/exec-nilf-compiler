#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace ny::detail {

inline constexpr std::size_t maximum_rooted_stage_chunk = 1024 * 1024;

struct RootedStageResult {
  bool ok = false;
  std::int64_t value = 0;
  std::string error;
};

struct RootedStageWindow {
  bool ok = false;
  std::vector<char> bytes;
  std::string error;
};

struct RootedStreamSeal {
  bool ok = false;
  std::int64_t size_bytes = 0;
  std::string sha256;
  std::string error;
};

struct RootedOwnedFileWitness {
  bool ok = false;
  std::int64_t size_bytes = 0;
  std::string revision;
  std::string sha256;
  std::string error;
};

class RootedFileStageRegistry {
public:
  RootedFileStageRegistry();
  ~RootedFileStageRegistry();
  RootedFileStageRegistry(const RootedFileStageRegistry &) = delete;
  RootedFileStageRegistry &operator=(const RootedFileStageRegistry &) = delete;

  RootedStageResult open(const std::string &root, const std::string &identity,
                         const std::string &partial, const std::string &destination,
                         std::int64_t expected_bytes, const std::string &expected_sha256);
  RootedStageResult open_check(const std::string &root, const std::string &identity,
                              const std::string &relative, std::int64_t expected_bytes,
                              const std::string &expected_sha256);
  RootedStageResult open_artifact_check(const std::string &root, const std::string &identity,
      const std::string &relative, std::int64_t expected_bytes, const std::string &expected_sha256);
  RootedStageResult open_owned_digest(const std::string &root, const std::string &identity,
      const std::string &relative, std::int64_t maximum_bytes);
  RootedOwnedFileWitness owned_witness(std::int64_t token) const;
  RootedStageResult open_reader(const std::string &root, const std::string &identity,
                               const std::string &relative, std::int64_t maximum_bytes);
  RootedStageResult open_removal(const std::string &root, const std::string &identity,
      const std::string &relative, std::int64_t maximum_bytes);
  RootedStageResult unlink_file(std::int64_t token);
  RootedStageResult open_linked_check(const std::string &root, const std::string &identity,
      const std::string &link, const std::string &relative, std::int64_t expected_bytes,
      const std::string &expected_sha256);
  RootedStageResult open_anonymous(const std::string &root, const std::string &identity,
      const std::string &relative, std::int64_t expected_bytes, const std::string &expected_sha256);
  RootedStageResult open_stream(const std::string &root, const std::string &identity,
      const std::string &relative, std::int64_t maximum_bytes);
  RootedStreamSeal seal_stream(std::int64_t token);
  RootedStageResult size(std::int64_t token);
  RootedStageResult verify(std::int64_t token, std::int64_t maximum_bytes);
  RootedStageWindow read_check(std::int64_t token, std::int64_t offset, std::int64_t maximum_bytes);
  RootedStageResult append(std::int64_t token, std::int64_t offset,
                           const char *bytes, std::size_t count);
  RootedStageResult copy_check(std::int64_t source, std::int64_t destination,
                              std::int64_t offset, std::int64_t maximum_bytes);
  RootedStageResult reset(std::int64_t token);
  RootedStageResult publish(std::int64_t token);
  RootedStageResult publish_link(std::int64_t token, const std::string &relative);
  RootedStageResult check_witness(std::int64_t token) const;
  RootedStageResult finish_check(std::int64_t token);
  RootedStageResult close(std::int64_t token, bool discard);
  void clear() noexcept;
  bool empty() const noexcept;

private:
  struct Stage;
  RootedStageResult open_entry(const std::string &root, const std::string &identity,
                               const std::string &relative, const std::string &destination,
      std::int64_t expected_bytes, const std::string &expected_sha256, bool read_only,
      const std::string *source_link = nullptr, bool measure_size = false, bool measure_digest = false);
  RootedStageResult open_unnamed(const std::string &root, const std::string &identity,
      const std::string &relative, std::int64_t byte_limit, const std::string &expected_sha256, bool streaming);
  std::unordered_map<std::int64_t, std::unique_ptr<Stage>> stages_;
};

} // namespace ny::detail
