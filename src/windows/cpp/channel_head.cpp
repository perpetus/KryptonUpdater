#include "krypton/updater/windows/channel_head.hpp"

#include "krypton/updater/build_target.hpp"
#include "krypton/updater/windows/release_security.hpp"

#include "krypton/updater/strict_json.hpp"
#include <windows.h>

#include <charconv>
#include <format>
#include <limits>
#include <stdexcept>

namespace kr::updater::windows {
namespace {
std::string String(const Poco::JSON::Object &object, const char *name) {
  const auto value = object.get(name);
  if (!value.isString())
    throw std::runtime_error("Invalid channel head field type.");
  return value.extract<std::string>();
}

std::uint64_t Decimal(const Poco::JSON::Object &object, const char *name) {
  const auto text = String(object, name);
  std::uint64_t value{};
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (text.empty() || text.front() == '0' || !value ||
      value > static_cast<std::uint64_t>(
                  std::numeric_limits<std::int64_t>::max()) ||
      error != std::errc{} || end != text.data() + text.size())
    throw std::runtime_error("Invalid channel head integer.");
  return value;
}
} // namespace

std::expected<ChannelHead, std::string>
ParseChannelHead(std::string_view bytes, std::optional<std::uint64_t> now) {
  constexpr std::string_view header{"KRHD\1\0\1\1\1\0\0\0", 12};
  constexpr std::string_view domain{"Krypton update channel head v1\0", 31};
  if (bytes.size() < 81 || bytes.size() > kChannelHeadLimit ||
      !bytes.starts_with(header))
    return std::unexpected("Invalid channel head envelope.");
  std::uint32_t length{};
  for (const unsigned char byte : bytes.substr(12, 4))
    length = length * 256 + byte;
  if (length != bytes.size() - 80)
    return std::unexpected("Invalid channel head body length.");
  auto input = std::string(domain);
  input.append(bytes.substr(0, 16 + length));
  if (!VerifyReleaseSignature(input, bytes.substr(16 + length)))
    return std::unexpected("Invalid channel head signature.");
  const auto body = bytes.substr(16, length);
  if (body.starts_with("\xef\xbb\xbf") ||
      !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, body.data(),
                           static_cast<int>(body.size()), nullptr, 0))
    return std::unexpected("Invalid channel head UTF-8.");
  try {
    auto root = ParseStrictJsonObject(body);
    if (!root || String(*root, "channel") !=
                     std::format("stable/win-{}", kBuildProcessor))
      return std::unexpected("Channel head processor or channel mismatch.");
    ChannelHead head;
    head.sequence = Decimal(*root, "sequence");
    head.issued = Decimal(*root, "issued");
    head.expires = Decimal(*root, "expires");
    head.version_text = String(*root, "version");
    const auto version = ParseBrowserVersion(head.version_text);
    if (!version || head.expires <= head.issued ||
        head.expires - head.issued > 7776000 ||
        (now && (head.expires <= *now ||
                 (head.issued > *now && head.issued - *now > 300))))
      return std::unexpected("Invalid or expired channel head.");
    head.version = *version;
    head.release_sha256 = String(*root, "release_sha256");
    if (head.release_sha256.size() != 64 ||
        head.release_sha256.find_first_not_of("0123456789abcdef") !=
            std::string::npos ||
        (root->has("urgency") && !root->get("urgency").isString()))
      return std::unexpected("Invalid channel head digest or urgency.");
    return head;
  } catch (const std::exception &) {
    return std::unexpected("Invalid channel head JSON.");
  }
}

bool MatchesChannelHead(const ChannelHead &head, const SignedRelease &release,
                        std::string_view original_json) {
  const auto digest = Sha256Bytes(original_json);
  return release.schema == 2 && head.version_text == release.version &&
         head.sequence == release.sequence && head.issued == release.issued &&
         head.expires == release.expires && digest &&
         *digest == head.release_sha256;
}

} // namespace kr::updater::windows
