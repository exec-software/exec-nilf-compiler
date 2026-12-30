#include "nildata_yaml.hpp"
#include "nildata.hpp"

#include <yaml.h>
#include <charconv>
#include <string_view>

namespace nil::data {

namespace {
using detail::json;

std::string_view view(const yaml_char_t *text) {
  return text ? std::string_view(reinterpret_cast<const char *>(text)) : std::string_view();
}

[[noreturn]] void invalid(const std::string &reason, yaml_mark_t mark) {
  throw std::runtime_error(reason + " at YAML line " + std::to_string(mark.line + 1) +
    ", column " + std::to_string(mark.column + 1));
}

class Event {
public:
  explicit Event(yaml_parser_t &parser) {
    if (!yaml_parser_parse(&parser, &item)) invalid("Malformed document", parser.problem_mark);
  }
  ~Event() { yaml_event_delete(&item); }
  Event(const Event &) = delete;
  Event &operator=(const Event &) = delete;

  yaml_event_t item{};
};

json numeric(std::string content) {
  const std::string initial = content;
  if (!content.empty() && content.front() == '+') content.erase(0, 1);
  if (content.empty() || (initial.front() == '+' && content.front() == '-')) return json::str(initial);
  const bool negative = content.front() == '-';
  const std::size_t start = negative ? 1 : 0;
  auto remainder = std::string_view(content).substr(start);
  if (!negative && remainder.size() > 2 && remainder[0] == '0' && (remainder[1] == 'x' || remainder[1] == 'o')) {
    std::uint64_t number = 0;
    const int base = remainder[1] == 'x' ? 16 : 8;
    remainder.remove_prefix(2);
    const auto parsed = std::from_chars(remainder.data(), remainder.data() + remainder.size(), number, base);
    if (parsed.ec == std::errc() && parsed.ptr == remainder.data() + remainder.size()) content = std::to_string(number);
  } else {
    if (!remainder.empty() && remainder.front() == '.') {
      if (remainder.size() == 1 || remainder[1] < '0' || remainder[1] > '9') return json::str(initial);
      content.insert(start, "0");
    }
    auto first = start;
    while (first + 1 < content.size() && content[first] == '0' && content[first + 1] >= '0' && content[first + 1] <= '9') ++first;
    content.erase(start, first - start);
    const auto dot = content.find('.');
    if (dot != std::string::npos && (dot + 1 == content.size() || content[dot + 1] == 'e' || content[dot + 1] == 'E'))
      content.insert(dot + 1, "0");
  }
  try {
    auto result = detail::json_parser(content).parse();
    if (result.type == json::kind::number) return result;
  } catch (const std::runtime_error &) {
    // A plain value with a numeric prefix, such as a date or an ID, is text.
  }
  return json::str(initial);
}

json plain_scalar(std::string content) {
  if (content.empty() || content == "~" || content == "null" || content == "Null" || content == "NULL") return {};
  if (content == "true" || content == "True" || content == "TRUE") return json::flag(true);
  if (content == "false" || content == "False" || content == "FALSE") return json::flag(false);
  if ((content.front() >= '0' && content.front() <= '9') || content.front() == '+' || content.front() == '-' || content.front() == '.')
    return numeric(std::move(content));
  return json::str(std::move(content));
}

class Decoder {
public:
  explicit Decoder(const std::string &source) {
    if (!yaml_parser_initialize(&parser_)) throw std::runtime_error("Could not initialize YAML decoding");
    yaml_parser_set_encoding(&parser_, YAML_UTF8_ENCODING);
    yaml_parser_set_input_string(&parser_, reinterpret_cast<const unsigned char *>(source.data()), source.size());
  }
  ~Decoder() { yaml_parser_delete(&parser_); }
  Decoder(const Decoder &) = delete;
  Decoder &operator=(const Decoder &) = delete;

  json document() {
    if (take().item.type != YAML_STREAM_START_EVENT) throw std::runtime_error("Malformed YAML stream");
    const auto start = take();
    if (start.item.type == YAML_STREAM_END_EVENT) return {};
    if (start.item.type != YAML_DOCUMENT_START_EVENT) invalid("Expected a document", start.item.start_mark);
    if (start.item.data.document_start.tag_directives.start != start.item.data.document_start.tag_directives.end)
      invalid("YAML tag directives are unavailable", start.item.start_mark);
    auto value = node(take().item, 0);
    const auto end = take();
    if (end.item.type != YAML_DOCUMENT_END_EVENT) invalid("Expected the end of the document", end.item.start_mark);
    const auto stream = take();
    if (stream.item.type != YAML_STREAM_END_EVENT) invalid("Expected a single YAML document", stream.item.start_mark);
    return value;
  }

private:
  Event take() { return Event(parser_); }

  json scalar(const yaml_event_t &event, bool key) {
    const auto &scalar = event.data.scalar;
    const auto tag = view(scalar.tag);
    if (scalar.anchor) invalid("YAML anchors are unavailable", event.start_mark);
    std::string value(reinterpret_cast<const char *>(scalar.value), scalar.length);
    if (tag == YAML_STR_TAG || tag == "!" || (tag.empty() && (key || scalar.style != YAML_PLAIN_SCALAR_STYLE)))
      return json::str(std::move(value));
    auto parsed = plain_scalar(std::move(value));
    const bool matched_tag = (tag == YAML_NULL_TAG && parsed.type == json::kind::null) ||
      (tag == YAML_BOOL_TAG && parsed.type == json::kind::boolean) ||
      (tag == YAML_INT_TAG && parsed.type == json::kind::number && parsed.text.find_first_of(".eE") == std::string::npos) ||
      (tag == YAML_FLOAT_TAG && parsed.type == json::kind::number);
    if (tag.empty() || (matched_tag && !key)) {
      if (tag == YAML_FLOAT_TAG && parsed.text.find_first_of(".eE") == std::string::npos) parsed.text += ".0";
      return parsed;
    }
    invalid("Unsupported YAML scalar tag", event.start_mark);
  }

  void count(const yaml_event_t &event, unsigned depth) {
    if (depth > max_depth) invalid("YAML nesting exceeds 32 levels", event.start_mark);
    if (++nodes_ > max_nodes) invalid("YAML exceeds 65536 values", event.start_mark);
  }

  json node(const yaml_event_t &event, unsigned depth) {
    count(event, depth);
    switch (event.type) {
    case YAML_ALIAS_EVENT: invalid("YAML aliases are unavailable", event.start_mark);
    case YAML_SCALAR_EVENT: return scalar(event, false);
    case YAML_SEQUENCE_START_EVENT: return sequence(event, depth);
    case YAML_MAPPING_START_EVENT: return mapping(event, depth);
    default: invalid("Expected a YAML value", event.start_mark);
    }
  }

  json sequence(const yaml_event_t &event, unsigned depth) {
    const auto tag = view(event.data.sequence_start.tag);
    if (event.data.sequence_start.anchor || (!tag.empty() && tag != YAML_SEQ_TAG && tag != "!"))
      invalid("Unsupported YAML sequence properties", event.start_mark);
    auto value = json::list();
    for (;;) {
      const auto child = take();
      if (child.item.type == YAML_SEQUENCE_END_EVENT) return value;
      value.array.push_back(node(child.item, depth + 1));
    }
  }

  json mapping(const yaml_event_t &event, unsigned depth) {
    const auto tag = view(event.data.mapping_start.tag);
    if (event.data.mapping_start.anchor || (!tag.empty() && tag != YAML_MAP_TAG && tag != "!"))
      invalid("Unsupported YAML mapping properties", event.start_mark);
    auto value = json::map();
    for (;;) {
      const auto child = take();
      if (child.item.type == YAML_MAPPING_END_EVENT) return value;
      if (child.item.type != YAML_SCALAR_EVENT) invalid("YAML mapping keys must be text", child.item.start_mark);
      count(child.item, depth + 1);
      auto key = scalar(child.item, true).text;
      if (value.object.find(key) != value.object.end()) invalid("Duplicate YAML mapping key", child.item.start_mark);
      value.object.emplace(std::move(key), node(take().item, depth + 1));
    }
  }

  yaml_parser_t parser_{};
  std::size_t nodes_ = 0;
};
} // namespace

detail::json decode_yaml(const std::string &source) { return Decoder(source).document(); }

} // namespace nil::data
