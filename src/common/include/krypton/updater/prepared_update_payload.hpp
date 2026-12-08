#pragma once

#include <filesystem>
#include <string>

namespace kr::updater {

struct PreparedUpdatePayload {
  std::filesystem::path directory;
  std::string manifest;
  std::string signature;
  std::string release_metadata;
};

} // namespace kr::updater
