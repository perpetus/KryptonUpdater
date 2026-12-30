#pragma once

#include <Poco/JSON/Object.h>
#include <Poco/JSON/ParseHandler.h>
#include <Poco/JSON/Parser.h>

#include <set>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace kr::updater {
namespace json_detail {
class UniqueMembers final : public Poco::JSON::ParseHandler {
public:
  void startObject() override {
    keys_.emplace_back();
    ParseHandler::startObject();
  }

  void endObject() override {
    keys_.pop_back();
    ParseHandler::endObject();
  }

  void key(const std::string &name) override {
    if (!keys_.back().insert(name).second)
      throw std::runtime_error("Duplicate JSON member.");
    ParseHandler::key(name);
  }

private:
  std::vector<std::set<std::string>> keys_;
};

} // namespace json_detail

[[nodiscard]] inline Poco::JSON::Object::Ptr
ParseStrictJsonObject(std::string_view bytes) {
  Poco::JSON::Parser parser(new json_detail::UniqueMembers);
  parser.setDepth(24);
  return parser.parse(std::string(bytes)).extract<Poco::JSON::Object::Ptr>();
}

} // namespace kr::updater
