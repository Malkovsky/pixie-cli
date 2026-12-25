#include "forest_mcp.h"

#include <pixie/decision_tree/model.h>
#include <simdjson.h>

#include <charconv>
#include <cmath>
#include <istream>
#include <limits>
#include <ostream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pixie_cli {
namespace {
using namespace std::string_view_literals;
using pixie::decision_tree::Model;
using Json = simdjson::dom::element;
constexpr size_t kLine = 1 << 20;
constexpr size_t kScores = 65536;
constexpr size_t kRows = 1024;

std::string Quote(std::string_view s) {
  std::string out = "\"";
  for (unsigned char c : s) {
    if (c < 32) {
      constexpr char hex[] = "0123456789abcdef";
      out += "\\u00";
      out += hex[c >> 4];
      out += hex[c & 15];
    } else {
      if (c == '"' || c == '\\') {
        out += '\\';
      }
      out += c;
    }
  }
  return out + '"';
}

std::string Tools(bool named) {
  std::string result = R"({"tools":[)";
  for (auto name : {"predict"sv, "predict_per_tree"sv, "validate_input"sv,
                    "model_schema"sv}) {
    if (name != "predict") {
      result += ',';
    }
    result += "{\"name\":" + Quote(name) + ",\"description\":";
    result += Quote(
        name == "predict" ? "Raw forest scores, not probabilities. Use null "
                            "for missing features."
        : name == "predict_per_tree"
            ? "Concatenated source-order tree outputs before scale and bias."
        : name == "validate_input"
            ? "Check feature count, names and numeric values."
            : "Describe the resident forest and feature order.");
    result +=
        R"(,"inputSchema":{"type":"object","additionalProperties":false,"properties":{)";
    if (name != "model_schema") {
      result +=
          R"("rows":{"type":"array","minItems":1,"maxItems":1024,"items":{"oneOf":[{"type":"array","items":{"type":["number","null"]}})";
      if (named) {
        result +=
            R"(,{"type":"object","additionalProperties":{"type":["number","null"]}})";
      }
      result += "]}}";
      if (name != "validate_input") {
        result += R"(,"tree_limit":{"type":"integer","minimum":0})";
      }
      if (name == "predict") {
        result += R"(,"accumulation":{"enum":["fast","accurate"]})";
      }
      result += R"(},"required":["rows"])";
    } else {
      result += '}';
    }
    result += "}}";
  }
  return result + "]}";
}

template <class T>
T Feature(Json value) {
  if (value.is_null()) {
    return std::numeric_limits<T>::quiet_NaN();
  }
  double x;
  if (value.get_double().get(x) || !std::isfinite(x) ||
      std::abs(x) > std::numeric_limits<T>::max()) {
    throw std::invalid_argument("Expected a representable number or null");
  }
  return static_cast<T>(x);
}

// The model and feature names outlive this session. No JSON views survive a
// request.
template <class T>
struct Session {
  const Model& model;
  std::unordered_map<std::string_view, size_t> names;
  std::vector<T> input;
  std::vector<double> scores;
  std::vector<bool> seen;
  std::string version;
  bool ready = false;

  explicit Session(const Model& m) : model(m) {
    for (auto& key : m.metadata().feature_names) {
      if (!simdjson::validate_utf8(key)) {
        throw std::invalid_argument("Invalid UTF-8 feature name");
      }
      if (!names.emplace(key, names.size()).second) {
        names.clear();
        break;
      }
    }
  }

  std::string schema() const {
    std::string s =
        "{\"feature_count\":" + std::to_string(model.feature_count()) +
        ",\"tree_count\":" + std::to_string(model.tree_count()) +
        ",\"output_count\":" + std::to_string(model.output_count()) +
        ",\"precision\":" + Quote(model.is_float32() ? "float32" : "float64") +
        ",\"feature_names\":[";
    for (auto& key : model.metadata().feature_names) {
      if (s.back() != '[') {
        s += ',';
      }
      s += Quote(key);
    }
    return s + "]}";
  }

  std::string call(std::string_view name, Json args) {
    if (name == "model_schema") {
      if (args.get_object().value().size()) {
        throw std::invalid_argument("Expected no arguments");
      }
      return schema();
    }
    size_t limit = model.tree_count();
    auto mode = pixie::decision_tree::Accumulation::Fast;
    unsigned fields = 0;
    const auto arguments = args.get_object().value();
    for (auto [key, v] : arguments) {
      unsigned bit = 0;
      if (key == "rows") {
        bit = 1;
      }
      if (key == "tree_limit" && name != "validate_input") {
        bit = 2;
        auto k = v.get_uint64().value();
        if (k > model.tree_count()) {
          throw std::invalid_argument("tree_limit exceeds tree count");
        }
        limit = k;
      }
      if (key == "accumulation" && name == "predict") {
        bit = 4;
        auto a = v.get_string().value();
        if (a == "accurate") {
          mode = pixie::decision_tree::Accumulation::Accurate;
        } else if (a != "fast") {
          throw std::invalid_argument("Expected fast or accurate");
        }
      }
      if (!bit || (fields & bit)) {
        throw std::invalid_argument("Unknown or duplicate tool argument");
      }
      fields |= bit;
    }
    auto rows = args["rows"].get_array().value();
    size_t n = rows.size(), width = model.feature_count();
    if (!n || n > kRows || width > kLine / n) {
      throw std::invalid_argument("Invalid batch size");
    }
    input.resize(n * width);
    size_t base = 0;
    for (auto row : rows) {
      if (row.is_array() && row.get_array().value().size() == width) {
        const auto values = row.get_array().value();
        for (auto v : values) {
          input[base++] = Feature<T>(v);
        }
      } else if (row.is_object() && !names.empty() &&
                 row.get_object().value().size() == width) {
        seen.assign(width, false);
        const auto features = row.get_object().value();
        for (auto [key, v] : features) {
          auto it = names.find(key);
          if (it == names.end() || seen[it->second]) {
            throw std::invalid_argument("Unknown or duplicate feature");
          }
          seen[it->second] = true;
          input[base + it->second] = Feature<T>(v);
        }
        base += width;
      } else {
        throw std::invalid_argument("Expected a complete feature row");
      }
    }
    if (name == "validate_input") {
      return R"({"valid":true})";
    }
    const bool parts = name == "predict_per_tree";
    size_t cols =
        parts ? model.tree_output_offsets()[limit] : model.output_count();
    if (cols > kScores / n) {
      throw std::invalid_argument(
          "Reduce batch or tree_limit to fit 65536 scores");
    }
    scores.resize(n * cols);
    if (parts) {
      model.predict_per_tree<T>(input, n, width, scores, limit);
    } else {
      model.predict<T>(input, n, width, scores, mode, limit);
    }
    std::string result = R"({"scores":[)";
    for (size_t i = 0; i < n; i++) {
      if (i) {
        result += ',';
      }
      result += '[';
      for (size_t j = 0; j < cols; j++) {
        double score = scores[i * cols + j];
        if (!std::isfinite(score)) {
          throw std::invalid_argument("Nonfinite score");
        }
        if (j) {
          result += ',';
        }
        char buf[64];
        auto end = std::to_chars(buf, buf + sizeof(buf), score,
                                 std::chars_format::general);
        result.append(buf, end.ptr);
      }
      result += ']';
    }
    return result + "]}";
  }

  std::string handle(Json request) {
    std::string id = "null";
    auto error = [&](int code, std::string_view msg) {
      return "{\"jsonrpc\":\"2.0\",\"id\":" + id +
             ",\"error\":{\"code\":" + std::to_string(code) +
             ",\"message\":" + Quote(msg) + "}}";
    };
    auto reply = [&](std::string value) {
      return "{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":" + value + "}";
    };
    std::string_view method, protocol;
    if (!request.is_object() || request["jsonrpc"].get_string().get(protocol) ||
        protocol != "2.0" || request["method"].get_string().get(method)) {
      return error(-32600, "Invalid Request");
    }
    auto key = request["id"];
    if (key.error()) {
      if (method == "notifications/initialized" && !version.empty()) {
        ready = true;
      }
      return {};
    }
    if (!key.is_string() && !key.is_int64() && !key.is_uint64()) {
      return error(-32600, "Invalid request id");
    }
    id = simdjson::to_string(key.value());
    if (method == "ping") {
      return reply("{}");
    }
    auto params = request["params"];
    if (method == "initialize") {
      std::string_view requested;
      if (!version.empty() ||
          params["protocolVersion"].get_string().get(requested)) {
        return error(-32602, "Invalid initialization");
      }
      version = requested == "2024-11-05" || requested == "2025-03-26" ||
                        requested == "2025-06-18"
                    ? requested
                    : "2025-11-25";
      return reply(
          "{\"protocolVersion\":" + Quote(version) +
          R"(,"capabilities":{"tools":{}},"serverInfo":{"name":"pixie-decision-forest","version":")" PIXIE_CLI_VERSION
          R"("}})");
    }
    if (!ready) {
      return error(-32002, "Server not initialized");
    }
    if (method == "tools/list") {
      return reply(Tools(!names.empty()));
    }
    if (method != "tools/call") {
      return error(-32601, "Method not found");
    }
    std::string_view name;
    if (params["name"].get_string().get(name) ||
        (name != "predict" && name != "predict_per_tree" &&
         name != "validate_input" && name != "model_schema")) {
      return error(-32602, "Unknown tool");
    }
    auto args = params["arguments"];
    std::string data;
    bool failed = false;
    try {
      if (name == "model_schema" && args.error()) {
        data = schema();
      } else {
        data = call(name, args.value());
      }
    } catch (const simdjson::simdjson_error&) {
      failed = true;
      data = "Invalid tool arguments";
    } catch (const std::invalid_argument& e) {
      failed = true;
      data = e.what();
    }
    auto result = R"({"content":[{"type":"text","text":)" + Quote(data) + "}]";
    if (failed) {
      result += R"(,"isError":true)";
    } else if (version >= "2025-06-18") {
      result += ",\"structuredContent\":" + data;
    }
    return reply(result + "}");
  }
};
}  // namespace

void ServeForest(const Model& model,
                 std::istream& input,
                 std::ostream& output) {
  simdjson::dom::parser parser;
  std::vector<char> line(kLine + 2 + simdjson::SIMDJSON_PADDING);
  auto run = [&](auto session) {
    while (true) {
      input.getline(line.data(), kLine + 2);
      if (input.bad()) {
        throw std::runtime_error("Cannot read MCP input");
      }
      if (input.eof() && !input.gcount()) {
        break;
      }
      auto length = input.gcount() - (input.eof() ? 0 : 1);
      Json request;
      if (input.fail() || length > static_cast<std::streamsize>(kLine) ||
          parser.parse(line.data(), length, false).get(request)) {
        if (input.fail()) {
          input.clear();
          input.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
        }
        output
            << R"({"jsonrpc":"2.0","id":null,"error":{"code":-32700,"message":"Invalid or oversized JSON"}})";
      } else {
        auto response = session.handle(request);
        if (response.empty()) {
          continue;
        }
        output << response;
      }
      if (!(output << '\n' << std::flush)) {
        throw std::runtime_error("Cannot write MCP response");
      }
    }
  };
  if (model.is_float32()) {
    run(Session<float>(model));
  } else {
    run(Session<double>(model));
  }
}
}  // namespace pixie_cli
