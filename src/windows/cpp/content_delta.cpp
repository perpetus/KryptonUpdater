#include "krypton/updater/windows/content_delta.hpp"

#include "krypton/updater/content_paths.hpp"
#include "krypton/updater/content_release.hpp"
#include "krypton/updater/windows/canonical_payload.hpp"
#include "krypton/updater/windows/locked_file.hpp"
#include "krypton/updater/windows/native_package_archive.hpp"
#include "krypton/updater/windows/release_security.hpp"
#include "krypton/updater/windows/zucchini_patch.hpp"

#include <windows.h>

#include <Poco/JSON/Array.h>
#include <Poco/JSON/Object.h>
#include <Poco/JSON/Parser.h>
#include <Poco/SHA2Engine.h>
#include <Poco/SevenZip/Archive.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>

namespace kr::updater::windows {
namespace {
namespace fs = std::filesystem;
using Archive = Poco::SevenZip::Archive;
using JsonObject = Poco::JSON::Object;
using JsonArray = Poco::JSON::Array;

constexpr std::size_t kMaxEntries = 2048;
constexpr std::uint64_t kMaxRecipeBytes = 4 * 1024 * 1024;
constexpr std::uint64_t kDiskReserve = 128ull * 1024 * 1024;

std::string Utf8(const fs::path &path) {
  const auto bytes = path.generic_u8string();
  return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

bool DataBlob(std::string_view name) {
  if (!name.starts_with("item-") || !name.ends_with(".bin") || name.size() > 13)
    return false;
  const auto number = name.substr(5, name.size() - 9);
  return !number.empty() &&
         number.find_first_not_of("0123456789") == number.npos;
}

using Inventory = std::map<std::string, Archive::ConstIterator, std::less<>>;

Inventory Files(const Archive &archive) {
  if (archive.size() > kMaxEntries)
    throw std::runtime_error("Too many entries in an update archive.");
  Inventory inventory;
  std::set<std::string, std::less<>> names;
  for (auto item = archive.begin(); item != archive.end(); ++item) {
    auto name = item->path();
    std::ranges::replace(name, '\\', '/');
    if (!IsContentPathSafe(name) || name.contains('/'))
      throw std::runtime_error("Unsafe path in an update archive.");
    auto folded = name;
    for (auto &ch : folded)
      ch = ContentAsciiLower(ch);
    if (!names.insert(std::move(folded)).second)
      throw std::runtime_error("Duplicate path in an update archive.");
    if (!item->isFile())
      throw std::runtime_error("Unexpected entry type in an update archive.");
    if (name != "recipe.json" && name != "frame-start.bin" &&
        name != "frame-end.bin" && !DataBlob(name))
      throw std::runtime_error("Unexpected file in the signed content delta.");
    inventory.emplace(std::move(name), item);
  }
  return inventory;
}

void ExtractBundle(Archive &archive, const Inventory &files,
                   const fs::path &directory, std::uint64_t size) {
  std::uint64_t total = 0;
  for (const auto &[name, item] : files) {
    if (item->size() > size - total)
      throw std::runtime_error(
          "Content delta exceeds its signed unpacked size.");
    total += item->size();
  }
  if (total != size)
    throw std::runtime_error("Content delta unpacked size mismatch.");
  fs::create_directory(directory);
  archive.extract(Utf8(directory));
  // Poco reports per-file extraction failures via events. Check that it
  // produced every listed file before reading the recipe.
  for (const auto &[name, item] : files) {
    const auto file = directory / name;
    if (!LockFileForVerification(file) || fs::file_size(file) != item->size())
      throw std::runtime_error("Content delta extraction was incomplete.");
  }
}

struct Operation {
  std::string path;
  std::string hash;
  std::uint64_t size{};
  std::string base_path;
  std::string base_hash;
  std::uint64_t base_size{};
  std::string blob;
  enum class Kind { kCopy, kPatch, kReplace } kind;
};

std::vector<Operation> ParseOperations(const JsonArray &array,
                                       const Inventory &files,
                                       std::set<std::string> &blobs) {
  if (array.size() > kMaxEntries)
    throw std::runtime_error("Too many content delta operations.");
  std::vector<Operation> entries;
  std::set<std::string> paths;
  const auto digest_valid = [](std::string_view hash) {
    return hash.size() == 64 &&
           hash.find_first_not_of("0123456789abcdef") == hash.npos;
  };
  entries.reserve(array.size());
  for (unsigned index = 0; index < array.size(); ++index) {
    const auto object = array.getObject(index);
    if (!object)
      throw std::runtime_error("Invalid content delta operation.");
    Operation entry;
    entry.path = object->getValue<std::string>("path");
    entry.hash = object->getValue<std::string>("sha256");
    entry.size = object->getValue<Poco::UInt64>("size");
    auto folded = entry.path;
    for (auto &ch : folded)
      ch = ContentAsciiLower(ch);
    if (!IsContentPathSafe(entry.path) || entry.size > kMaxCanonicalPayload ||
        !digest_valid(entry.hash) || !paths.insert(std::move(folded)).second)
      throw std::runtime_error("Unsafe content delta target.");
    const auto kind = object->getValue<std::string>("op");
    if (kind == "copy")
      entry.kind = Operation::Kind::kCopy;
    else if (kind == "patch")
      entry.kind = Operation::Kind::kPatch;
    else if (kind == "replace")
      entry.kind = Operation::Kind::kReplace;
    else
      throw std::runtime_error("Invalid content delta operation kind.");
    if (entry.kind != Operation::Kind::kReplace) {
      entry.base_path = object->getValue<std::string>("base_path");
      entry.base_hash = object->getValue<std::string>("base_sha256");
      entry.base_size = object->getValue<Poco::UInt64>("base_size");
      if (!IsContentPathSafe(entry.base_path) ||
          !digest_valid(entry.base_hash) ||
          entry.base_size > kMaxCanonicalPayload)
        throw std::runtime_error("Unsafe content delta base.");
    }
    if (entry.kind != Operation::Kind::kCopy) {
      entry.blob = object->getValue<std::string>("blob");
      if (!DataBlob(entry.blob) || !files.contains(entry.blob) ||
          !blobs.insert(entry.blob).second)
        throw std::runtime_error("Missing or reused content delta blob.");
    }
    entries.push_back(std::move(entry));
  }
  return entries;
}

void CopyInstalledFile(const fs::path &application, const ContentBaseFile &file,
                       const fs::path &destination) {
  const auto fail = [&](std::string_view reason) {
    throw std::runtime_error("Installed delta base " + file.path + ": " +
                             std::string(reason));
  };
  const auto source = application / file.path;
  if (!VersionManager::IsPlainDirectory(source.parent_path()))
    fail("parent is missing or is a reparse point");
  ScopedFileHandle input(CreateFileW(
      source.c_str(), GENERIC_READ,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,
      nullptr));
  if (input.get() == INVALID_HANDLE_VALUE)
    fail("file could not be opened for shared reading");
  FILE_ATTRIBUTE_TAG_INFO attributes{};
  LARGE_INTEGER size{};
  if (!GetFileInformationByHandleEx(input.get(), FileAttributeTagInfo,
                                    &attributes, sizeof(attributes)) ||
      (attributes.FileAttributes &
       (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)))
    fail("file is not a regular installed file");
  if (!GetFileSizeEx(input.get(), &size) || size.QuadPart < 0 ||
      static_cast<std::uint64_t>(size.QuadPart) != file.size)
    fail("file size differs from the signed base");
  std::ofstream output(destination, std::ios::binary | std::ios::trunc);
  if (!output)
    fail("could not create its private snapshot");
  Poco::SHA2Engine sha256;
  std::array<char, 65536> buffer{};
  std::uint64_t copied = 0;
  for (;;) {
    DWORD length = 0;
    if (!ReadFile(input.get(), buffer.data(), static_cast<DWORD>(buffer.size()),
                  &length, nullptr))
      fail("read failed during snapshot");
    if (!length)
      break;
    if (length > file.size - copied)
      fail("file grew during snapshot");
    output.write(buffer.data(), length);
    if (!output)
      fail("could not write its private snapshot");
    sha256.update(buffer.data(), length);
    copied += length;
  }
  output.close();
  if (!output || copied != file.size ||
      Poco::DigestEngine::digestToHex(sha256.digest()) != file.sha256)
    fail("snapshot size or hash differs from the signed base");
}

using BaseFiles =
    std::map<std::string_view, const ContentBaseFile *, std::less<>>;

fs::path Materialize(const Operation &entry, const BaseFiles &base_files,
                     const fs::path &application, const fs::path &bundle,
                     const fs::path &scratch,
                     std::optional<ZucchiniPatchHelper> &helper) {
  auto file = bundle / entry.blob;
  if (entry.kind != Operation::Kind::kReplace) {
    const auto base = scratch / "base.bin";
    CopyInstalledFile(application, *base_files.at(entry.base_path), base);
    file = base;
    if (entry.kind == Operation::Kind::kPatch) {
      if (!helper) {
        auto created = ZucchiniPatchHelper::Create();
        if (!created)
          throw std::runtime_error(created.error());
        helper.emplace(std::move(*created));
      }
      {
        const auto lock = LockFileForVerification(base);
        if (!lock || !FileMatches(base, entry.base_size, entry.base_hash))
          throw std::runtime_error("Private installed snapshot changed: " +
                                   entry.base_path);
        file = scratch / "patched.bin";
        constexpr DWORD kPatchTimeoutMs = 90'000;
        const auto result = helper->Apply(base, bundle / entry.blob, file,
                                          entry.size, kPatchTimeoutMs);
        if (!result)
          throw std::runtime_error("File " + entry.path + ": " +
                                   result.error());
      }
      fs::remove(base);
    }
  }
  if (!FileMatches(file, entry.size, entry.hash))
    throw std::runtime_error("Reconstructed file failed verification: " +
                             entry.path);
  return file;
}

void Append(std::ofstream &output, const fs::path &source) {
  std::ifstream input(source, std::ios::binary);
  if (!input)
    throw std::runtime_error("Could not open a content delta member.");
  if (input.peek() != std::ifstream::traits_type::eof())
    output << input.rdbuf();
  if (!output || input.bad())
    throw std::runtime_error("Could not write the canonical native archive.");
}

} // namespace

std::expected<void, std::string>
ReconstructContentPayload(const ContentRelease &release,
                          const ContentDelta &delta,
                          const fs::path &application, const fs::path &patch,
                          const fs::path &workspace) {
  try {
    const auto patch_lock = LockFileForVerification(patch);
    if (!patch_lock ||
        !FileMatches(patch, delta.asset.size, delta.asset.sha256))
      return std::unexpected(
          "The signed content delta no longer matches its transport.");
    if (const auto resources = CheckDeltaResources(
            workspace,
            release.stored_payload_size + delta.unpacked_size + kDiskReserve);
        !resources)
      return resources;
    Archive packed(Utf8(patch));
    const auto artifacts = Files(packed);
    const auto bundle = workspace / "bundle";
    ExtractBundle(packed, artifacts, bundle, delta.unpacked_size);
    const auto recipe_bytes =
        ReadBoundedFile(bundle / "recipe.json", kMaxRecipeBytes);
    const auto target_inventory = VerifyPackageInventory(
        release.stored_manifest,
        DecodePackageSignature(release.stored_signature));
    if (!recipe_bytes || !target_inventory)
      return std::unexpected(
          "The recipe or signed target inventory is unavailable.");
    Poco::JSON::Parser parser;
    parser.setDepth(12);
    const auto recipe = parser.parse(*recipe_bytes).extract<JsonObject::Ptr>();
    if (!recipe || recipe->getValue<int>("schema") != 1)
      return std::unexpected("Unsupported content delta recipe.");
    const auto members_array = recipe->getArray("members");
    const auto loose_array = recipe->getArray("loose");
    if (!members_array || !loose_array || members_array->empty())
      return std::unexpected("The content delta recipe is incomplete.");
    std::set<std::string> blobs;
    const auto members = ParseOperations(*members_array, artifacts, blobs);
    const auto loose = ParseOperations(*loose_array, artifacts, blobs);
    if (blobs.size() + 3 != artifacts.size())
      return std::unexpected("The content delta contains unreferenced files.");
    const auto frame_start = bundle / "frame-start.bin";
    const auto frame_end = bundle / "frame-end.bin";
    const auto prefix = ReadBoundedFile(frame_start, 32);
    const auto trailer_bytes = fs::file_size(frame_end);
    if (!prefix || prefix->size() != 32 ||
        !prefix->starts_with("7z\xbc\xaf\x27\x1c") || trailer_bytes == 0 ||
        trailer_bytes > kMaxRecipeBytes)
      return std::unexpected("Invalid framing for the target native archive.");
    const auto *target_entry =
        target_inventory->GetEntry(kNativePackageArchive);
    if (!target_entry || !VersionManager::IsPlainDirectory(application))
      return std::unexpected(
          "The signed native archive or installed base directory is missing.");
    BaseFiles base_files;
    for (const auto &base : delta.base_files)
      base_files.emplace(base.source, &base);
    auto remaining_base_files = base_files;
    const auto verify_source = [&](const Operation &entry,
                                   std::string_view scope) {
      if (entry.kind == Operation::Kind::kReplace)
        return;
      const auto found = base_files.find(entry.base_path);
      if (found == base_files.end() || !entry.base_path.starts_with(scope) ||
          found->second->size != entry.base_size ||
          found->second->sha256 != entry.base_hash)
        throw std::runtime_error(
            "The signed installed file alias does not match: " +
            entry.base_path);
      remaining_base_files.erase(entry.base_path);
    };
    std::uint64_t total = 32 + trailer_bytes;
    std::uint64_t largest_pair = 0;
    for (const auto &entry : members) {
      verify_source(entry, "member/");
      if (total > target_entry->size_bytes ||
          entry.size > target_entry->size_bytes - total)
        return std::unexpected(
            "Native archive reconstruction exceeds the signed size.");
      total += entry.size;
      largest_pair = std::max(largest_pair, entry.size + entry.base_size);
    }
    if (total != target_entry->size_bytes)
      return std::unexpected(
          "Native archive reconstruction has the wrong size.");
    for (const auto &entry : loose) {
      verify_source(entry, "loose/");
      const auto *expected = target_inventory->GetEntry(entry.path);
      if (!expected || entry.path == kNativePackageArchive ||
          IsContentPrerequisite(entry.path) ||
          entry.size != expected->size_bytes || entry.hash != expected->sha256)
        return std::unexpected(
            "Loose file does not match the target inventory.");
      largest_pair = std::max(largest_pair, entry.size + entry.base_size);
    }
    if (!remaining_base_files.empty())
      return std::unexpected("The content delta lists unused installed files.");
    const auto scratch_budget =
        std::max(largest_pair, target_entry->size_bytes);
    if (const auto resources =
            CheckDeltaResources(workspace, release.stored_payload_size +
                                               scratch_budget + kDiskReserve);
        !resources)
      return resources;
    const auto scratch = workspace / "scratch";
    fs::create_directory(scratch);
    const auto output = workspace / "payload";
    fs::create_directory(output);
    std::optional<ZucchiniPatchHelper> helper;
    const auto native = output / kNativePackageArchive;
    std::ofstream stream(native, std::ios::binary | std::ios::trunc);
    Append(stream, frame_start);
    for (const auto &entry : members) {
      const auto file =
          Materialize(entry, base_files, application, bundle, scratch, helper);
      Append(stream, file);
      if (entry.kind != Operation::Kind::kReplace)
        fs::remove(file);
    }
    Append(stream, frame_end);
    stream.close();
    if (!stream ||
        !FileMatches(native, target_entry->size_bytes, target_entry->sha256))
      return std::unexpected(
          "The reconstructed native archive does not match its signature.");
    for (const auto &entry : loose) {
      const auto file =
          Materialize(entry, base_files, application, bundle, scratch, helper);
      const auto destination = output / entry.path;
      fs::create_directories(destination.parent_path());
      fs::copy_file(file, destination);
      if (entry.kind != Operation::Kind::kReplace)
        fs::remove(file);
    }
    if (!VerifyPayloadFiles(output, *target_inventory, true))
      return std::unexpected(
          "The reconstructed package does not match the signed inventory.");
    return {};
  } catch (const std::exception &error) {
    return std::unexpected(
        std::string("Content delta reconstruction failed: ") + error.what());
  }
}

} // namespace kr::updater::windows
