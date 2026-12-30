#pragma once

#include <Poco/JSON/Object.h>

#include "krypton/updater/release_manifest.hpp"

namespace kr::updater::release_fields {

// Shared fields of the two signed release schemas. Callers verify the detached
// signature over the original metadata bytes before parsing.
[[nodiscard]] Poco::JSON::Object::Ptr Parse(std::string_view json,
                                            bool strict = false);
[[nodiscard]] bool IsDigest(std::string_view value);
[[nodiscard]] SignedAsset ParseAsset(const Poco::JSON::Object::Ptr &object,
                                     std::string_view extension);
[[nodiscard]] SignedRelease ParseCommon(const Poco::JSON::Object &root,
                                        int schema, std::string_view repository,
                                        std::uint64_t now, bool allow_expired);

} // namespace kr::updater::release_fields
