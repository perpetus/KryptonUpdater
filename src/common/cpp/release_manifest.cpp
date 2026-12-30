#include "krypton/updater/release_manifest.hpp"
#include "krypton/updater/manifest_verifier.hpp"
#include "krypton/updater/strict_json.hpp"
#include "release_fields.hpp"
#include <Poco/JSON/Array.h>
#include <Poco/JSON/Object.h>
#include <Poco/JSON/Parser.h>
#include <Poco/URI.h>
#include <algorithm>
#include <charconv>
#include <format>
#include <stdexcept>

namespace kr::updater {
namespace {
bool SafeUrl(std::string_view value) {
  if (!value.starts_with("https://") || value.size() > 2048 ||
      value.find_first_of("#\\") != value.npos ||
      std::ranges::any_of(
          value, [](unsigned char ch) { return ch <= 32 || ch >= 127; }))
    return false;
  auto authority = value.substr(8);
  authority = authority.substr(0, authority.find_first_of("/?"));
  if (authority.contains('@'))
    return false;
  const Poco::URI url{std::string(value)};
  auto host = url.getHost();
  std::ranges::transform(host, host.begin(), [](char ch) {
    return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch;
  });
  if (host.ends_with('.'))
    host.pop_back();
  const auto last = host.rfind('.');
  return last != host.npos && last + 1 < host.size() && host[last + 1] >= 'a' &&
         host[last + 1] <= 'z' && !host.ends_with(".localhost") &&
         !host.contains('%') && url.getPort() == 443;
}

bool SafeName(std::string_view value) {
  if (value.empty() || value.size() > 180 || value.find("..") != value.npos)
    return false;
  for (const char ch : value)
    if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
          (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.'))
      return false;
  return true;
}
} // namespace

namespace release_fields {
bool IsDigest(std::string_view value) {
  if (value.size() != 64)
    return false;
  for (const char ch : value)
    if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f')))
      return false;
  return true;
}
SignedAsset ParseAsset(const Poco::JSON::Object::Ptr &object,
                       std::string_view extension) {
  if (!object)
    throw std::runtime_error("Missing release asset.");
  const auto size = object->getValue<Poco::Int64>("size");
  SignedAsset asset{object->getValue<std::string>("name"),
                    object->getValue<std::string>("sha256"),
                    size > 0 ? static_cast<std::uint64_t>(size) : 0};
  if (!SafeName(asset.name) || !asset.name.ends_with(extension) ||
      !IsDigest(asset.sha256) || !asset.size ||
      asset.size > 2ull * 1024 * 1024 * 1024)
    throw std::runtime_error("Invalid release asset.");
  if (object->has("urls")) {
    const auto urls = object->getArray("urls");
    if (!urls || !urls->size() || urls->size() > 16)
      throw std::runtime_error("Invalid release asset URL list.");
    for (unsigned index = 0; index < urls->size(); ++index) {
      const auto &value = urls->get(index);
      if (!value.isString())
        throw std::runtime_error("Invalid release asset URL.");
      auto url = value.extract<std::string>();
      if (!SafeUrl(url) || std::ranges::contains(asset.urls, url))
        throw std::runtime_error("Invalid or duplicate release asset URL.");
      asset.urls.push_back(std::move(url));
    }
  }
  return asset;
}
} // namespace release_fields
std::expected<BrowserVersion, std::string>
ParseBrowserVersion(std::string_view text) {
  BrowserVersion version{};
  for (std::size_t index = 0; index < version.size(); ++index) {
    const auto dot = text.find('.');
    if ((index < 3) != (dot != text.npos))
      return std::unexpected("Expected a four-part browser version.");
    const auto part = text.substr(0, dot);
    const auto [end, error] =
        std::from_chars(part.data(), part.data() + part.size(), version[index]);
    if (part.empty() || error != std::errc{} ||
        end != part.data() + part.size() || version[index] > 65535 ||
        (part.size() > 1 && part.front() == '0'))
      return std::unexpected("Invalid browser version.");
    if (index < 3)
      text.remove_prefix(dot + 1);
  }
  return version;
}
namespace release_fields {
Poco::JSON::Object::Ptr Parse(std::string_view json, bool strict) {
  if (json.empty() || json.size() > 16 * 1024 * 1024)
    throw std::runtime_error("Invalid release metadata size.");
  if (strict)
    return ParseStrictJsonObject(json);
  Poco::JSON::Parser parser;
  parser.setDepth(24);
  auto root =
      parser.parse(std::string(json)).extract<Poco::JSON::Object::Ptr>();
  if (!root)
    throw std::runtime_error("Invalid release metadata.");
  return root;
}

SignedRelease ParseCommon(const Poco::JSON::Object &root, int schema,
                          std::string_view repository, std::uint64_t now,
                          bool allow_expired) {
  if (root.getValue<int>("schema") != schema ||
      root.getValue<std::string>("repository") != repository ||
      root.getValue<std::string>("channel") != "stable")
    throw std::runtime_error("Release channel or repository mismatch.");
  SignedRelease release;
  release.schema = schema;
  release.version = root.getValue<std::string>("version");
  release.tag = root.getValue<std::string>("tag");
  const auto version = ParseBrowserVersion(release.version);
  if (!version || release.tag != "v" + release.version)
    throw std::runtime_error("Invalid release version or tag.");
  const auto issued = root.getValue<Poco::Int64>("issued");
  const auto expires = root.getValue<Poco::Int64>("expires");
  const auto sequence = root.getValue<Poco::Int64>("sequence");
  if (issued <= 0 || expires <= issued || sequence <= 0 ||
      (!allow_expired && (static_cast<std::uint64_t>(issued) > now + 300 ||
                          static_cast<std::uint64_t>(expires) <= now)) ||
      expires - issued > 90 * 86400)
    throw std::runtime_error(
        "The signed release is expired or has an invalid timestamp.");
  release.issued = static_cast<std::uint64_t>(issued);
  release.expires = static_cast<std::uint64_t>(expires);
  release.sequence = static_cast<std::uint64_t>(sequence);
  release.full = ParseAsset(root.getObject("full"), ".7z");
  release.package_manifest = root.getValue<std::string>("package_manifest");
  release.package_signature = root.getValue<std::string>("package_signature");
  if (release.package_signature.size() != 128 ||
      !IsDigest(release.package_signature.substr(0, 64)) ||
      !IsDigest(release.package_signature.substr(64)))
    throw std::runtime_error("Invalid package signature.");
  const auto parsed = ManifestVerifier::ParseJson(release.package_manifest);
  if (!parsed.first)
    throw std::runtime_error("Invalid package file manifest.");
  const auto native = std::format("{}.{}.{}-dev.{}", (*version)[0],
                                  (*version)[1], (*version)[2], (*version)[3]);
  if (parsed.first->version.ToString() != native)
    throw std::runtime_error("Package version mismatch.");
  return release;
}
} // namespace release_fields

std::expected<SignedRelease, std::string>
ParseSignedRelease(std::string_view json, std::string_view repository,
                   std::uint64_t now, bool allow_expired) {
  try {
    const auto root = release_fields::Parse(json);
    auto release =
        release_fields::ParseCommon(*root, 1, repository, now, allow_expired);
    const auto version = ParseBrowserVersion(release.version);
    const auto deltas = root->getArray("deltas");
    if (!deltas || deltas->size() > 4)
      return std::unexpected("Invalid delta list.");
    for (std::size_t index = 0; index < deltas->size(); ++index) {
      const auto object = deltas->getObject(static_cast<unsigned>(index));
      ReleaseDelta delta{release_fields::ParseAsset(object, ".delta"),
                         object->getValue<std::string>("base_version"),
                         object->getValue<std::string>("base_sha256"),
                         object->optValue<std::string>("algorithm", "msdelta")};
      const auto base = ParseBrowserVersion(delta.base_version);
      if (!base || *base >= *version ||
          !release_fields::IsDigest(delta.base_sha256) ||
          delta.asset.size >= release.full.size)
        return std::unexpected("Invalid delta base or size.");
      release.deltas.push_back(std::move(delta));
    }
    return release;
  } catch (const std::runtime_error &error) {
    return std::unexpected(error.what());
  } catch (const std::exception &) {
    return std::unexpected("Malformed signed release metadata.");
  }
}
} // namespace kr::updater
