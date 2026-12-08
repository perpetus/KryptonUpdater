#pragma once

#include "krypton/updater/windows/prerequisites.hpp"

#include <stop_token>

namespace kr::updater {
struct ContentRelease;
}

namespace kr::updater::windows {

// The signed release and the payload directory outlive the callback.
[[nodiscard]] PrerequisiteFetch
MakeContentPrerequisiteFetch(const ContentRelease &release,
                             const std::filesystem::path &payload,
                             std::stop_token stop = {});

} // namespace kr::updater::windows
